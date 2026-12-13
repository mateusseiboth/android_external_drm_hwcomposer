/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <dlfcn.h>
#include <drm_fourcc.h>
#include <linux/dma-buf.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <xf86drm.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <list>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "hwc/ClientTargetBlitter.h"
#include "utils/log.h"

/* The copy done by the GPU of the display, the way reverse PRIME does it: the
 * client target (linear, in the renderer's memory) is imported as a texture,
 * and a full-screen quad draws it into a scanout buffer of this GPU.
 *
 * Android's libEGL only opens the Android platform, which is the GPU that
 * renders, so Mesa's EGL driver is loaded by hand and asked for the device
 * that owns the display's render node (EGL_EXT_platform_device). */

namespace android::drm_hwcomposer {

namespace {

#ifdef __LP64__
constexpr const char *kMesaEgl = "/vendor/lib64/egl/libEGL_mesa.so";
#else
constexpr const char *kMesaEgl = "/vendor/lib/egl/libEGL_mesa.so";
#endif

constexpr uint32_t kDestinationFormat = DRM_FORMAT_XRGB8888;
constexpr int kMaxDevices = 16;
/* Client targets the GPU keeps imported: a swapchain is three to five. */
constexpr size_t kMaxSources = 5;

using GetProcAddressFn = void *(*)(const char *);
using EglImageTargetTextureFn = void (*)(GLenum, void *);

const char *const kVertexShader =
    "attribute vec2 pos;\n"
    "varying vec2 uv;\n"
    "void main() {\n"
    "  uv = pos * 0.5 + 0.5;\n"
    "  gl_Position = vec4(pos, 0.0, 1.0);\n"
    "}\n";

/* The alpha of a client target is not for the screen. */
const char *const kFragmentShader =
    "precision mediump float;\n"
    "varying vec2 uv;\n"
    "uniform sampler2D tex;\n"
    "void main() {\n"
    "  gl_FragColor = vec4(texture2D(tex, uv).rgb, 1.0);\n"
    "}\n";

auto FindRenderNode(int drm_fd) -> std::string {
  drmDevicePtr device = nullptr;
  if (drmGetDevice2(drm_fd, 0, &device) != 0) {
    return {};
  }
  std::string node;
  if ((device->available_nodes & (1 << DRM_NODE_RENDER)) != 0) {
    node = device->nodes[DRM_NODE_RENDER];
  }
  drmFreeDevice(&device);
  return node;
}

class EglBlitter : public ClientTargetBlitter {
 public:
  ~EglBlitter() override {
    if (display_ == EGL_NO_DISPLAY) {
      return;
    }
    DestroySlots();
    if (program_ != 0) {
      gl_delete_program_(program_);
    }
    DestroySources();
    egl_make_current_(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (context_ != EGL_NO_CONTEXT) {
      egl_destroy_context_(display_, context_);
    }
    egl_terminate_(display_);
  }

  auto GetName() const -> const char * override {
    return "EGL";
  }

  auto GetDestinationFormat(const BufferInfo & /*src*/) const
      -> uint32_t override {
    return kDestinationFormat;
  }

  void Flush() override {
    DestroySources();
  }

  auto Init(int drm_fd) -> bool {
    const std::string node = FindRenderNode(drm_fd);
    if (node.empty()) {
      ALOGW("EGL copy: the display's device has no render node");
      return false;
    }
    if (!LoadEgl() || !OpenDisplay(node) || !CreateContext() || !LoadGles() ||
        !BuildProgram()) {
      return false;
    }
    ALOGI("EGL copy ready on %s (%s, %s)", node.c_str(),
          gl_get_string_(GL_RENDERER), gl_get_string_(GL_VERSION));
    return true;
  }

  auto Blit(const BufferInfo &src, const ScanoutBuffer &dst,
            const SubmittedFn &on_submitted) -> bool override {
    ForgetOtherPools(dst.pool_id);
    Slot *slot = GetSlot(dst);
    if (slot == nullptr) {
      return false;
    }
    Source *source = GetSource(src);
    if (source == nullptr) {
      return false;
    }

    gl_bind_texture_(GL_TEXTURE_2D, source->texture);
    gl_bind_framebuffer_(GL_FRAMEBUFFER, slot->fbo);
    gl_viewport_(0, 0, GLsizei(dst.bi.width), GLsizei(dst.bi.height));
    gl_use_program_(program_);
    gl_draw_arrays_(GL_TRIANGLE_STRIP, 0, 4);
    /* The driver's submit puts the read of the client target among the
     * fences of its dma-buf, which is what the renderer has to wait for before
     * it draws into the buffer again. */
    gl_flush_();
    on_submitted(ExportFence(src));
    /* The commit follows: the pixels must be there by now. */
    gl_finish_();

    const GLenum error = gl_get_error_();
    ALOGE_IF(error != GL_NO_ERROR, "EGL copy: GL error 0x%x", error);
    return error == GL_NO_ERROR;
  }

 private:
  /* What the GPU keeps per scanout buffer: the buffer as a texture, drawn to
   * through a framebuffer object. */
  struct Slot {
    EGLImageKHR image{EGL_NO_IMAGE_KHR};
    GLuint texture{};
    GLuint fbo{};
  };

  /* A client target the GPU has imported. The renderer cycles through a few
   * buffers, so each one is imported once and kept: importing makes the
   * driver build and tear down the buffer's mapping in its own memory, which
   * costs more than the copy itself when done for every frame. |fd| is a
   * duplicate of the buffer's dma-buf, which keeps |inode| from being
   * reused while the entry lives. */
  struct Source {
    ino_t inode{};
    uint32_t width{};
    uint32_t height{};
    uint32_t format{};
    uint32_t pitch{};
    uint32_t offset{};
    uint64_t modifier{};
    int fd{-1};
    EGLImageKHR image{EGL_NO_IMAGE_KHR};
    GLuint texture{};
  };

  /* The fences of |src| (its dma-buf's reservation), the read of the copy
   * just submitted among them. */
  static auto ExportFence(const BufferInfo &src) -> SharedFd {
    struct dma_buf_export_sync_file arg {
      .flags = DMA_BUF_SYNC_WRITE, .fd = -1,
    };
    if (ioctl(src.prime_fds[0], DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &arg) != 0) {
      static std::atomic<uint32_t> failures;
      const uint32_t count = ++failures;
      ALOGW_IF(IsLogDue(count),
               "EGL copy: no fence of the client target (%s), it is released "
               "without one (%u times)",
               strerror(errno), count);
      return {};
    }
    return MakeSharedFd(arg.fd);
  }

  template <typename Fn>
  auto Load(Fn &fn, const char *name) -> bool {
    fn = reinterpret_cast<Fn>(get_proc_address_(name));
    ALOGW_IF(fn == nullptr, "EGL copy: %s is missing", name);
    return fn != nullptr;
  }

  auto LoadEgl() -> bool {
    library_ = dlopen(kMesaEgl, RTLD_NOW | RTLD_LOCAL);
    if (library_ == nullptr) {
      ALOGW("EGL copy: no Mesa EGL (%s): %s", kMesaEgl, dlerror());
      return false;
    }
    get_proc_address_ = reinterpret_cast<GetProcAddressFn>(
        dlsym(library_, "eglGetProcAddress"));
    if (get_proc_address_ == nullptr) {
      ALOGW("EGL copy: eglGetProcAddress is missing");
      return false;
    }
    return Load(egl_query_devices_, "eglQueryDevicesEXT") &&
           Load(egl_query_device_string_, "eglQueryDeviceStringEXT") &&
           Load(egl_get_platform_display_, "eglGetPlatformDisplayEXT") &&
           Load(egl_initialize_, "eglInitialize") &&
           Load(egl_terminate_, "eglTerminate") &&
           Load(egl_query_string_, "eglQueryString") &&
           Load(egl_bind_api_, "eglBindAPI") &&
           Load(egl_choose_config_, "eglChooseConfig") &&
           Load(egl_create_context_, "eglCreateContext") &&
           Load(egl_destroy_context_, "eglDestroyContext") &&
           Load(egl_make_current_, "eglMakeCurrent") &&
           Load(egl_create_image_, "eglCreateImageKHR") &&
           Load(egl_destroy_image_, "eglDestroyImageKHR") &&
           Load(egl_get_error_, "eglGetError");
  }

  auto OpenDisplay(const std::string &node) -> bool {
    std::array<EGLDeviceEXT, kMaxDevices> devices{};
    EGLint count = 0;
    if (egl_query_devices_(kMaxDevices, devices.data(), &count) != EGL_TRUE) {
      ALOGW("EGL copy: eglQueryDevicesEXT failed (0x%x)", egl_get_error_());
      return false;
    }
    EGLDeviceEXT device = EGL_NO_DEVICE_EXT;
    for (EGLint i = 0; i < count; i++) {
      const char *path = egl_query_device_string_(devices[i],
                                                  EGL_DRM_RENDER_NODE_FILE_EXT);
      if (path != nullptr && node == path) {
        device = devices[i];
      }
    }
    if (device == EGL_NO_DEVICE_EXT) {
      ALOGW("EGL copy: none of the %d EGL devices is %s", count, node.c_str());
      return false;
    }

    display_ = egl_get_platform_display_(EGL_PLATFORM_DEVICE_EXT, device,
                                         nullptr);
    EGLint major = 0;
    EGLint minor = 0;
    if (display_ == EGL_NO_DISPLAY ||
        egl_initialize_(display_, &major, &minor) != EGL_TRUE) {
      ALOGW("EGL copy: no EGL display on %s (0x%x)", node.c_str(),
            egl_get_error_());
      display_ = EGL_NO_DISPLAY;
      return false;
    }
    const std::string extensions = egl_query_string_(display_, EGL_EXTENSIONS);
    if (extensions.find("EGL_EXT_image_dma_buf_import") == std::string::npos ||
        extensions.find("EGL_KHR_image_base") == std::string::npos) {
      ALOGW("EGL copy: %s has no dma-buf import", node.c_str());
      return false;
    }
    return true;
  }

  auto CreateContext() -> bool {
    egl_bind_api_(EGL_OPENGL_ES_API);
    const std::array<EGLint, 5> config_attribs = {EGL_SURFACE_TYPE,
                                                  EGL_PBUFFER_BIT,
                                                  EGL_RENDERABLE_TYPE,
                                                  EGL_OPENGL_ES2_BIT, EGL_NONE};
    EGLConfig config = nullptr;
    EGLint count = 0;
    egl_choose_config_(display_, config_attribs.data(), &config, 1, &count);
    const std::array<EGLint, 3> context_attribs = {EGL_CONTEXT_CLIENT_VERSION,
                                                   2, EGL_NONE};
    context_ = egl_create_context_(display_, count > 0 ? config : nullptr,
                                   EGL_NO_CONTEXT, context_attribs.data());
    if (context_ == EGL_NO_CONTEXT) {
      ALOGW("EGL copy: no GLES2 context (0x%x)", egl_get_error_());
      return false;
    }
    if (egl_make_current_(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, context_) !=
        EGL_TRUE) {
      ALOGW("EGL copy: eglMakeCurrent failed (0x%x)", egl_get_error_());
      return false;
    }
    return true;
  }

  auto LoadGles() -> bool {
    return Load(gl_get_string_, "glGetString") &&
           Load(gl_get_error_, "glGetError") &&
           Load(gl_create_shader_, "glCreateShader") &&
           Load(gl_shader_source_, "glShaderSource") &&
           Load(gl_compile_shader_, "glCompileShader") &&
           Load(gl_get_shaderiv_, "glGetShaderiv") &&
           Load(gl_create_program_, "glCreateProgram") &&
           Load(gl_attach_shader_, "glAttachShader") &&
           Load(gl_bind_attrib_location_, "glBindAttribLocation") &&
           Load(gl_link_program_, "glLinkProgram") &&
           Load(gl_get_programiv_, "glGetProgramiv") &&
           Load(gl_use_program_, "glUseProgram") &&
           Load(gl_delete_shader_, "glDeleteShader") &&
           Load(gl_delete_program_, "glDeleteProgram") &&
           Load(gl_gen_textures_, "glGenTextures") &&
           Load(gl_delete_textures_, "glDeleteTextures") &&
           Load(gl_bind_texture_, "glBindTexture") &&
           Load(gl_tex_parameteri_, "glTexParameteri") &&
           Load(gl_gen_framebuffers_, "glGenFramebuffers") &&
           Load(gl_delete_framebuffers_, "glDeleteFramebuffers") &&
           Load(gl_bind_framebuffer_, "glBindFramebuffer") &&
           Load(gl_framebuffer_texture_, "glFramebufferTexture2D") &&
           Load(gl_check_framebuffer_, "glCheckFramebufferStatus") &&
           Load(gl_viewport_, "glViewport") &&
           Load(gl_vertex_attrib_pointer_, "glVertexAttribPointer") &&
           Load(gl_enable_vertex_attrib_array_, "glEnableVertexAttribArray") &&
           Load(gl_draw_arrays_, "glDrawArrays") &&
           Load(gl_flush_, "glFlush") &&
           Load(gl_finish_, "glFinish") &&
           Load(gl_image_target_texture_, "glEGLImageTargetTexture2DOES");
  }

  auto CompileShader(GLenum type, const char *source) -> GLuint {
    const GLuint shader = gl_create_shader_(type);
    gl_shader_source_(shader, 1, &source, nullptr);
    gl_compile_shader_(shader);
    GLint ok = 0;
    gl_get_shaderiv_(shader, GL_COMPILE_STATUS, &ok);
    if (ok == GL_TRUE) {
      return shader;
    }
    ALOGW("EGL copy: shader did not compile");
    gl_delete_shader_(shader);
    return 0;
  }

  auto BuildProgram() -> bool {
    const GLuint vertex = CompileShader(GL_VERTEX_SHADER, kVertexShader);
    const GLuint fragment = CompileShader(GL_FRAGMENT_SHADER, kFragmentShader);
    if (vertex == 0 || fragment == 0) {
      return false;
    }
    program_ = gl_create_program_();
    gl_attach_shader_(program_, vertex);
    gl_attach_shader_(program_, fragment);
    gl_bind_attrib_location_(program_, 0, "pos");
    gl_link_program_(program_);
    gl_delete_shader_(vertex);
    gl_delete_shader_(fragment);
    GLint ok = 0;
    gl_get_programiv_(program_, GL_LINK_STATUS, &ok);
    if (ok != GL_TRUE) {
      ALOGW("EGL copy: shader program did not link");
      return false;
    }

    gl_use_program_(program_);
    gl_vertex_attrib_pointer_(0, 2, GL_FLOAT, GL_FALSE, 0, kQuad.data());
    gl_enable_vertex_attrib_array_(0);
    return true;
  }

  auto GetSource(const BufferInfo &src) -> Source * {
    struct stat st {};
    if (fstat(src.prime_fds[0], &st) != 0) {
      ALOGE("EGL copy: cannot identify the client target");
      return nullptr;
    }
    for (auto it = sources_.begin(); it != sources_.end(); ++it) {
      if (IsSameSource(*it, st.st_ino, src)) {
        sources_.splice(sources_.begin(), sources_, it);
        return &sources_.front();
      }
    }
    auto source = CreateSource(st.st_ino, src);
    if (!source) {
      return nullptr;
    }
    sources_.push_front(*source);
    while (sources_.size() > kMaxSources) {
      DestroySource(sources_.back());
      sources_.pop_back();
    }
    return &sources_.front();
  }

  static auto IsSameSource(const Source &source, ino_t inode,
                           const BufferInfo &src) -> bool {
    return source.inode == inode && source.width == src.width &&
           source.height == src.height && source.format == src.format &&
           source.pitch == src.pitches[0] && source.offset == src.offsets[0] &&
           source.modifier == src.modifiers[0];
  }

  auto CreateSource(ino_t inode, const BufferInfo &src)
      -> std::optional<Source> {
    Source source{
        .inode = inode,
        .width = src.width,
        .height = src.height,
        .format = src.format,
        .pitch = src.pitches[0],
        .offset = src.offsets[0],
        .modifier = src.modifiers[0],
        .fd = dup(src.prime_fds[0]),
    };
    if (source.fd < 0) {
      ALOGE("EGL copy: cannot keep the client target");
      return std::nullopt;
    }
    const std::array<EGLint, 17> attribs = {
        EGL_WIDTH,
        EGLint(src.width),
        EGL_HEIGHT,
        EGLint(src.height),
        EGL_LINUX_DRM_FOURCC_EXT,
        EGLint(src.format),
        EGL_DMA_BUF_PLANE0_FD_EXT,
        source.fd,
        EGL_DMA_BUF_PLANE0_OFFSET_EXT,
        EGLint(src.offsets[0]),
        EGL_DMA_BUF_PLANE0_PITCH_EXT,
        EGLint(src.pitches[0]),
        EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT,
        EGLint(source.modifier & 0xffffffffU),
        EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT,
        EGLint(source.modifier >> 32U),
        EGL_NONE,
    };
    source.image = egl_create_image_(display_, EGL_NO_CONTEXT,
                                     EGL_LINUX_DMA_BUF_EXT, nullptr,
                                     attribs.data());
    if (source.image == EGL_NO_IMAGE_KHR) {
      ALOGE("EGL copy: cannot import the client target (0x%x)",
            egl_get_error_());
      close(source.fd);
      return std::nullopt;
    }
    gl_gen_textures_(1, &source.texture);
    gl_bind_texture_(GL_TEXTURE_2D, source.texture);
    gl_tex_parameteri_(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    gl_tex_parameteri_(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    gl_tex_parameteri_(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    gl_tex_parameteri_(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    gl_image_target_texture_(GL_TEXTURE_2D, source.image);
    return source;
  }

  void DestroySource(Source &source) {
    gl_delete_textures_(1, &source.texture);
    egl_destroy_image_(display_, source.image);
    close(source.fd);
  }

  void DestroySources() {
    for (auto &source : sources_) {
      DestroySource(source);
    }
    sources_.clear();
  }

  auto GetSlot(const ScanoutBuffer &dst) -> Slot * {
    auto found = slots_.find(&dst);
    if (found != slots_.end()) {
      return &found->second;
    }
    auto slot = CreateSlot(dst);
    if (!slot) {
      return nullptr;
    }
    return &slots_.emplace(&dst, *slot).first->second;
  }

  auto CreateSlot(const ScanoutBuffer &dst) -> std::optional<Slot> {
    const uint64_t modifier = dst.bi.modifiers[0];
    const std::array<EGLint, 17> attribs = {
        EGL_WIDTH,
        EGLint(dst.bi.width),
        EGL_HEIGHT,
        EGLint(dst.bi.height),
        EGL_LINUX_DRM_FOURCC_EXT,
        EGLint(dst.bi.format),
        EGL_DMA_BUF_PLANE0_FD_EXT,
        dst.bi.prime_fds[0],
        EGL_DMA_BUF_PLANE0_OFFSET_EXT,
        0,
        EGL_DMA_BUF_PLANE0_PITCH_EXT,
        EGLint(dst.bi.pitches[0]),
        EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT,
        EGLint(modifier & 0xffffffffU),
        EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT,
        EGLint(modifier >> 32U),
        EGL_NONE,
    };
    Slot slot;
    slot.image = egl_create_image_(display_, EGL_NO_CONTEXT,
                                   EGL_LINUX_DMA_BUF_EXT, nullptr,
                                   attribs.data());
    if (slot.image == EGL_NO_IMAGE_KHR) {
      ALOGE("EGL copy: cannot import a scanout buffer (0x%x)",
            egl_get_error_());
      return std::nullopt;
    }
    gl_gen_textures_(1, &slot.texture);
    gl_bind_texture_(GL_TEXTURE_2D, slot.texture);
    gl_image_target_texture_(GL_TEXTURE_2D, slot.image);
    gl_gen_framebuffers_(1, &slot.fbo);
    gl_bind_framebuffer_(GL_FRAMEBUFFER, slot.fbo);
    gl_framebuffer_texture_(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                            slot.texture, 0);
    const GLenum status = gl_check_framebuffer_(GL_FRAMEBUFFER);
    if (status != GL_FRAMEBUFFER_COMPLETE) {
      ALOGE("EGL copy: scanout buffer is not renderable (status 0x%x)", status);
      DestroySlot(slot);
      return std::nullopt;
    }
    return slot;
  }

  void DestroySlot(Slot &slot) {
    gl_delete_framebuffers_(1, &slot.fbo);
    gl_delete_textures_(1, &slot.texture);
    egl_destroy_image_(display_, slot.image);
  }

  void DestroySlots() {
    for (auto &entry : slots_) {
      DestroySlot(entry.second);
    }
    slots_.clear();
  }

  /* A new pool replaces the buffers, which may be freed right after. */
  void ForgetOtherPools(uint64_t pool_id) {
    if (pool_id == pool_id_) {
      return;
    }
    DestroySlots();
    pool_id_ = pool_id;
  }

  static constexpr std::array<GLfloat, 8> kQuad = {-1.F, -1.F, 1.F, -1.F,
                                                   -1.F, 1.F,  1.F, 1.F};

  void *library_ = nullptr;
  GetProcAddressFn get_proc_address_ = nullptr;

  EGLDisplay display_ = EGL_NO_DISPLAY;
  EGLContext context_ = EGL_NO_CONTEXT;
  GLuint program_ = 0;
  /* The most recently used first. */
  std::list<Source> sources_;
  uint64_t pool_id_ = 0;
  std::map<const ScanoutBuffer *, Slot> slots_;

  PFNEGLQUERYDEVICESEXTPROC egl_query_devices_ = nullptr;
  PFNEGLQUERYDEVICESTRINGEXTPROC egl_query_device_string_ = nullptr;
  PFNEGLGETPLATFORMDISPLAYEXTPROC egl_get_platform_display_ = nullptr;
  EGLBoolean (*egl_initialize_)(EGLDisplay, EGLint *, EGLint *) = nullptr;
  EGLBoolean (*egl_terminate_)(EGLDisplay) = nullptr;
  const char *(*egl_query_string_)(EGLDisplay, EGLint) = nullptr;
  EGLBoolean (*egl_bind_api_)(EGLenum) = nullptr;
  EGLBoolean (*egl_choose_config_)(EGLDisplay, const EGLint *, EGLConfig *,
                                   EGLint, EGLint *) = nullptr;
  EGLContext (*egl_create_context_)(EGLDisplay, EGLConfig, EGLContext,
                                    const EGLint *) = nullptr;
  EGLBoolean (*egl_destroy_context_)(EGLDisplay, EGLContext) = nullptr;
  EGLBoolean (*egl_make_current_)(EGLDisplay, EGLSurface, EGLSurface,
                                  EGLContext) = nullptr;
  PFNEGLCREATEIMAGEKHRPROC egl_create_image_ = nullptr;
  PFNEGLDESTROYIMAGEKHRPROC egl_destroy_image_ = nullptr;
  EGLint (*egl_get_error_)() = nullptr;

  const GLubyte *(*gl_get_string_)(GLenum) = nullptr;
  GLenum (*gl_get_error_)() = nullptr;
  GLuint (*gl_create_shader_)(GLenum) = nullptr;
  void (*gl_shader_source_)(GLuint, GLsizei, const GLchar *const *,
                            const GLint *) = nullptr;
  void (*gl_compile_shader_)(GLuint) = nullptr;
  void (*gl_get_shaderiv_)(GLuint, GLenum, GLint *) = nullptr;
  GLuint (*gl_create_program_)() = nullptr;
  void (*gl_attach_shader_)(GLuint, GLuint) = nullptr;
  void (*gl_bind_attrib_location_)(GLuint, GLuint, const GLchar *) = nullptr;
  void (*gl_link_program_)(GLuint) = nullptr;
  void (*gl_get_programiv_)(GLuint, GLenum, GLint *) = nullptr;
  void (*gl_use_program_)(GLuint) = nullptr;
  void (*gl_delete_shader_)(GLuint) = nullptr;
  void (*gl_delete_program_)(GLuint) = nullptr;
  void (*gl_gen_textures_)(GLsizei, GLuint *) = nullptr;
  void (*gl_delete_textures_)(GLsizei, const GLuint *) = nullptr;
  void (*gl_bind_texture_)(GLenum, GLuint) = nullptr;
  void (*gl_tex_parameteri_)(GLenum, GLenum, GLint) = nullptr;
  void (*gl_gen_framebuffers_)(GLsizei, GLuint *) = nullptr;
  void (*gl_delete_framebuffers_)(GLsizei, const GLuint *) = nullptr;
  void (*gl_bind_framebuffer_)(GLenum, GLuint) = nullptr;
  void (*gl_framebuffer_texture_)(GLenum, GLenum, GLenum, GLuint,
                                  GLint) = nullptr;
  GLenum (*gl_check_framebuffer_)(GLenum) = nullptr;
  void (*gl_viewport_)(GLint, GLint, GLsizei, GLsizei) = nullptr;
  void (*gl_vertex_attrib_pointer_)(GLuint, GLint, GLenum, GLboolean, GLsizei,
                                    const void *) = nullptr;
  void (*gl_enable_vertex_attrib_array_)(GLuint) = nullptr;
  void (*gl_draw_arrays_)(GLenum, GLint, GLsizei) = nullptr;
  void (*gl_flush_)() = nullptr;
  void (*gl_finish_)() = nullptr;
  EglImageTargetTextureFn gl_image_target_texture_ = nullptr;
};

}  // namespace

auto CreateEglBlitter(int drm_fd) -> std::unique_ptr<ClientTargetBlitter> {
  auto blitter = std::make_unique<EglBlitter>();
  if (!blitter->Init(drm_fd)) {
    return nullptr;
  }
  return blitter;
}

}  // namespace android::drm_hwcomposer

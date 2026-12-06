# Testing the two-GPU display path in the QEMU VM

drm_hwcomposer treats a display as "another GPU's" when its DRM device is not the
one that owns the render node (`DrmDevice::IsRenderGpu()`, see `FindRenderGpu()`
in `drm/DrmDevice.cpp`). Those displays get the client backend and the copy
thread of `hwc/ClientTargetCopier`. The VM can reproduce that with a second,
display-only KMS device.

## Start the VM with a second display device

`~/android/buildkit/tools/vmtest/run.sh` already starts a render GPU
(`-device virtio-vga-gl`, virgl) and takes extra QEMU arguments from `VM_EXTRA`.
Add a display-only card:

```
VM_EXTRA="-device bochs-display" ~/android/buildkit/tools/vmtest/run.sh
```

Other choices for the second card, all with no render node:

| Device | Guest driver | Note |
| --- | --- | --- |
| `-device bochs-display` | `bochs` (DRM_BOCHS) | Simplest. Linear 32 bpp dumb buffers, one CRTC. |
| `-device qxl` | `qxl` (DRM_QXL) | Has a render node-less KMS side too; heavier. |
| `-device virtio-gpu-pci` (second, no virgl) | `virtio_gpu` | Gets a render node too, so it would count as a render GPU and not reproduce the case. Prefer bochs. |

Use a second window or `-vnc`: with `VM_DISPLAY=sdl,gl=on` only the first card
is shown in the SDL window. The second card needs its own display head, so
for a visual check start with VNC (the default of `run.sh`, `-vnc 127.0.0.1:9`),
which shows both cards as separate consoles, or add a monitor screendump:
`screendump` on the QEMU monitor socket (`/mnt/ssd/vm/mon.sock`) with the device
selected by `-device bochs-display,id=disp2` and `screendump file.ppm
device=disp2`.

## Kernel

Both drivers are built as modules in our kernel (`fedora-7.2.config`:
`CONFIG_DRM_BOCHS=m`, `CONFIG_DRM_QXL=m`; `bochs.ko` and `qxl.ko` are in
`out/kernel-pc/modules-install/lib/modules/7.2.15-lineage-pc/kernel/drivers/gpu/drm/`).
`CONFIG_DRM_SIMPLEDRM=y` is on, but simpledrm only takes a firmware
framebuffer and would not bind to the second card.

Check in the guest (adb shell, root):

```
ls /dev/dri               # card0 renderD128 (virtio), card1 (bochs, NO renderD129)
lsmod | grep -E 'bochs|virtio_gpu'
cat /sys/class/drm/card*/device/boot_vga
```

If `bochs` is not loaded, `modprobe bochs` (or add it to the modules the init
loads). `card1` must exist and have a connected connector.

## What to look at

```
adb logcat -d | grep -E 'drmhwc|drm-hwc' 
```

Expected lines, in order:

1. `... is not on the GPU that renders (...)`: the device was classified.
2. `Display N is on another GPU than the renderer: it shows copies of its client target`
3. `Client target copy path of a display of another GPU: CPU`, preceded by
   `EGL copy: the display's device has no render node`. bochs has no GPU, so the
   VM can only exercise the CPU blitter.
4. `Pool of 5 scanout buffers WxH XRGB8888/ABGR8888 ...`
5. `First client target copy (CPU): ...`
6. Every 2 s while frames flow: `Client target copy (CPU): X frames/s, copy avg
   A ms max M ms, D frames/s dropped, F failed in all`.

Behaviour to check:

* Display 0 does not stutter while the second card is animated (move a window,
  play the clock/animation). SurfaceFlinger's `dumpsys SurfaceFlinger` frame
  stats must show no jank from presentDisplay of display N.
* The second screen follows changes and holds the last frame when nothing
  changes. It never goes black between frames.
* `dumpsys SurfaceFlinger | grep -i skipped` and `logcat | grep "Frame skipped"`
  stay empty after the first frame.
* Unplug/replug is not possible with bochs; toggle power with
  the power button (screen off, then on), and check that the second screen comes
  back (the copier falls back to a normal commit when the display was off).

## What the VM cannot prove

* The EGL path (`Client target copy path ...: EGL`, `EGL copy ready on
  /dev/dri/renderD129 (...)`). It needs a second GPU with a render node and Mesa
  EGL on it (nouveau on the laptop). bochs has none, so the VM always takes the
  CPU path. The thread, the buffer pool, the page flips, the drop of
  intermediate frames and the logging are all exercised; the GPU copy and
  nouveau's scanout of the result are only provable on the laptop.
* Timing of a CPU copy over PCIe into VRAM: bochs memory is plain RAM, so the
  copy times in the VM are far lower than on the laptop.

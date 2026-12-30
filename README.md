drm\_hwcomposer
======

Patches to drm\_hwcomposer are very much welcome, we really want this to be the
universal HW composer implementation for Android and similar platforms. So
please bring on porting patches, bugfixes, improvements for documentation and
new features.

A short list of contribution guidelines:
* Submit changes via gitlab merge requests on gitlab.freedesktop.org.
* drm\_hwcomposer is Apache 2.0 Licensed and we require contributions to follow
  the developer's certificate of origin: http://developercertificate.org/.
* When submitting new code please follow the naming conventions documented in
  the generated documentation. Also please make full use of all the helpers and
  convenience macros provided by drm\_hwcomposer. The below command can help
  you with formatting of your patches:

    ```
    git diff | clang-format-diff-19 -p 1 -style=file
    ```

* Hardware specific changes should be tested on relevant platforms before
  committing.

If you need inspiration, please checkout our [TODO issues][1].

Happy hacking!

[1]: https://gitlab.freedesktop.org/drm-hwcomposer/drm-hwcomposer/issues?label_name%5B%5D=TODO

LineageOS for PCs: overlay planes on AMD
------

`ro.vendor.hwc.use_overlay_planes` (`0`, `1`, `panel`) picks the displays that
put layers on overlay planes; `vendor.hwc.drm.use_overlay_planes` overrides it
from the next frame on, so it can be tried without a new build (after
`adb root`):

    adb shell setprop vendor.hwc.drm.use_overlay_planes panel
    adb shell setprop vendor.hwc.drm.use_overlay_planes ""   # back to the build's value

`panel` gives overlay planes only to the built-in panel, and only while it is
the only display. On amdgpu (#351) the panel gets the primary plane, 1 overlay
plane and the cursor plane: DC blends at most 4 planes per stream, the overlay
cursor can take one, and all screens share 4 display pipes on DCN 2.1 and 3.5,
so one stays free for a monitor that is plugged in. Layers amdgpu refuses on any
plane (less than 24x12 pixels on the screen, shrunk more than 4 times, grown
more than 16 times) go to the client target. A layout refused in a test commit
or at present waits 16 frames, then twice as long after each further refusal.

To be tested on real hardware, DCN 2.1 (Renoir/Lucienne, 1002:164C) and DCN 3.5
(ROG Flow Z13, Panel Replay), with the setprop above:

1. Move the pointer over the status bar and the taskbar for a minute, play a
   video in a window, drag and resize windows: no flicker, no hang, no reset.
2. Plug a monitor in and out with a window animating on the panel: the monitor
   lights up on the first try and its taskbar stays when the screen stands
   still; the panel uses its overlay plane again after the monitor goes.
3. Leave the panel idle until it self refreshes, then move the pointer (DCN 3.5).

Logs (`adb logcat -s drmhwc`, `adb shell dmesg`, `adb shell dumpsys SurfaceFlinger`):

* Start: `at most 4 planes on one CRTC, the cursor plane included, 1 kept free`.
* Success: "Composition efficiency" in dumpsys SurfaceFlinger goes up while a
  window animates, "Failed to commit frames" stays 0, and dmesg has no
  `dc_state_add_plane`, `can not attach plane_state` or amdgpu reset lines.
* Failure: the count in `Plane layout refused by the driver (N times)` keeps
  climbing, `Failed to commit pset`, SurfaceFlinger's
  `Invalid device requested composition type change` at every frame, or the
  kernel lines above. Turn it off with the second setprop and send the logs.

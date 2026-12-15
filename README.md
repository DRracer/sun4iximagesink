# sun4iximagesink: zero-copy GStreamer video sink for X11

A GStreamer video sink for the A10/A20 that shows hardware-decoded video on a display overlay
plane while X is running: the decoder's tiled NV12 buffers go to the plane as dma-bufs, without a
CPU copy. The plane follows the X window (position, size, closing); an X window can also be given
to it through `GstVideoOverlay` (embedding in a player).

Needs:
- An Armbian kernel for the A10/A20 (`sunxi`, `current` or `edge`) from December 2026 or later,
  with the overlay plane opted in: add `extraargs=sun4i_backend.client_planes=0xa` to
  `/boot/armbianEnv.txt` (keep other `extraargs` on the same line) and reboot. An authenticated
  X client may then use overlay layers 1 and 3.
- A patched gst-plugins-bad, so that `v4l2slh264dec` exports its buffers with the tiled DRM
  modifier: [`0002-v4l2codecs-map-sunxi-tiled-nv12-to-drm.patch`](https://github.com/DRracer/cubie/tree/main/userspace/gstreamer)
  (to be sent upstream).

Install the package from the [releases](https://github.com/DRracer/sun4iximagesink/releases):

```sh
sudo apt install ./gstreamer1.0-sun4iximagesink_0.1.0_armhf.deb
```

Or build and install on the board:

```sh
sudo apt install meson ninja-build libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev \
                 libdrm-dev libx11-dev libx11-xcb-dev libxcb-dri2-0-dev
meson setup build --prefix=/usr --libdir=lib/arm-linux-gnueabihf
ninja -C build
sudo ninja -C build install
```

Play:

```sh
gst-launch-1.0 filesrc location=clip.mp4 ! qtdemux ! h264parse ! v4l2slh264dec ! sun4iximagesink
gst-play-1.0 --flags=0x57 clip.mp4      # playbin with native-video, see below
```

The sink has rank primary, so `playbin3` picks it. Use `flags=native-video` (0x57): with the
default flags playbin inserts `deinterlace`, `videobalance` and `videoconvert`, which pull the
frames into system memory and de-tile them on the CPU (many dropped frames at 1080p). With
native-video the chain is zero-copy; 1080p25 H.264 played without drops on the A20.

For players, the VDPAU driver ([vdpau-sun4i](https://github.com/DRracer/vdpau-sun4i)) is the more complete path
(mpv, MPlayer); this sink is for GStreamer pipelines.

Licence: LGPL-2.1-or-later, like GStreamer (see `COPYING`). The design follows the idea of
Rockchip's `rkximagesink` (an X11 window with the video on a DRM plane).

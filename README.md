<p align="center">
  <img src="Swiftmony/Assets.xcassets/AppIcon.appiconset/AppIcon.png" width="96" alt="">
</p>

<h1 align="center">Swiftmony</h1>

<p align="center">Run HarmonyOS 7 on iOS with a C++ virtual kernel and a native SwiftUI interface.</p>

<p align="center">
  <strong>English</strong> · <a href="README.zh.md">简体中文</a> · <a href="README.ja.md">日本語</a> · <a href="docs/building.md">Build</a>
</p>

Swiftmony is an experimental iOS port of [Droidmony](https://github.com/NarYuki/Droidmony). It runs the ARM64 programs from HarmonyOS firmware locally, without a full-system virtual machine. The setup guide and system UI come from HarmonyOS itself.

<p align="center">
  <a href="docs/screenshots/setup.png"><img src="docs/screenshots/setup.png" width="31%" alt="HarmonyOS 7 setup"></a>
  <a href="docs/screenshots/desktop.png"><img src="docs/screenshots/desktop.png" width="31%" alt="HarmonyOS home screen"></a>
  <a href="docs/screenshots/settings.png"><img src="docs/screenshots/settings.png" width="31%" alt="HarmonyOS Settings"></a>
</p>

## What it does

- **Manage containers.** Download a firmware package or import a local ZIP. Each container keeps its own encrypted `/data` archive and stores its key in the iOS Keychain.
- **Start HarmonyOS.** Follow the system services as they start, open the display, and interact with the system using touch and the Back, Home and Power buttons.
- **Render graphics and video.** An EGL and OpenGL ES bridge draws the interface. VideoToolbox decodes H.264 and HEVC with hardware acceleration when available.
- **Play system sounds.** The primary HarmonyOS audio driver sends PCM audio to Core Audio. You can toggle sound before starting a container.
- **Connect over Ethernet.** Optional networking gives HarmonyOS a virtual `eth0` interface with DHCP, DNS and outbound access to the public IPv4 internet.
- **Follow the device.** HarmonyOS reads the iOS clock, battery level and charging state. The status view shows the guest’s IP address and traffic totals.
- **Explore the system.** Run the firmware’s shell and command-line tools, inspect boot progress, and share logs from SwiftUI.

## How it works

The [ARM64 runtime](Swiftmony/Runtime/Arm64) loads user-space programs from read-only system images. It interprets instructions and uses JIT compilation when iOS permits it. The [virtual kernel](Swiftmony/Runtime/Kernel) handles Linux system calls, schedules processes and threads, manages memory, and routes Binder transactions.

[Guest drivers](Drivers) connect HarmonyOS to [iOS display, video and input services](Swiftmony/Runtime/Devices). The HarmonyOS compositor produces each frame. SwiftUI presents it and sends touch events back to the guest.

## Credits and license

Swiftmony builds on [Droidmony](https://github.com/NarYuki/Droidmony), [arm64emu-user](https://github.com/sylirre/arm64emu-user) and [OpenHarmony](https://github.com/openharmony). It is an independent project. Firmware is supplied separately by the user.

Swiftmony is licensed under the [GNU AGPL v3.0](LICENSE). See [third-party notices](Swiftmony/Licenses/Projects.txt) for component licenses and credits.

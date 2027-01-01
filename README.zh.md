<p align="center">
  <img src="Swiftmony/Assets.xcassets/AppIcon.appiconset/AppIcon.png" width="96" alt="">
</p>

<h1 align="center">Swiftmony</h1>

<p align="center">用 C++ 编写的虚拟内核，在 iOS 上本地运行鸿蒙 7.0。</p>

<p align="center">
  <a href="README.md">English</a> · <strong>简体中文</strong> · <a href="README.ja.md">日本語</a> · <a href="docs/building.md">构建指南</a>
</p>

Swiftmony 是 [Droidmony](https://github.com/NarYuki/Droidmony) 的实验性 iOS 移植。它直接加载鸿蒙固件中的 ARM64 用户态程序，无需运行整机虚拟机。容器管理和操作界面使用原生 SwiftUI 控件，首次设置向导和系统画面由鸿蒙自身绘制。

<p align="center">
  <a href="docs/screenshots/setup.png"><img src="docs/screenshots/setup.png" width="23%" alt="鸿蒙 7 首次设置向导"></a>
  <a href="docs/screenshots/desktop.png"><img src="docs/screenshots/desktop.png" width="23%" alt="鸿蒙桌面"></a>
  <a href="docs/screenshots/settings.png"><img src="docs/screenshots/settings.png" width="23%" alt="鸿蒙设置"></a>
  <a href="docs/screenshots/keyboard.png"><img src="docs/screenshots/keyboard.png" width="23%" alt="在鸿蒙设置中使用 iOS 系统键盘输入拼音"></a>
</p>

## 主要功能

- **管理多个容器**。支持在线下载固件或导入本地 ZIP。每个容器独立保存加密的 `/data` 存档，密钥存放在 iOS 钥匙串中。
- **启动鸿蒙**。查看启动进度，切换全屏，使用多点触控手势和返回、主页、电源、音量等按键。
- **键盘和指针**。从工具栏调出 iOS 系统键盘，也可以连接外接键盘。输入中文时，用键盘输入拼音，在鸿蒙输入法中选词。鼠标和触控板支持移动指针、点击和滚动。
- **图形与视频**。通过 EGL 和 OpenGL ES 渲染系统界面，使用 VideoToolbox 解码 H.264 和 HEVC 视频，优先使用硬件加速。
- **系统声音**。鸿蒙音频驱动通过 Core Audio 播放 PCM 音频。启动容器前可以选择是否播放系统声音。
- **虚拟以太网**。按需开启联网，鸿蒙通过虚拟网卡 `eth0` 自动获取 IP 地址、解析域名并访问 IPv4 公网。
- **设备状态**。鸿蒙可读取 iOS 的系统时间、电量和充电状态。性能悬浮窗显示帧率、指令执行速度和内存用量，运行状态页还可查看 IP 地址、流量和实时网速。
- **系统工具**。运行固件自带的 Shell 和命令行程序，在 SwiftUI 界面中查看启动状态、浏览和分享日志。

## 工作原理

[ARM64 运行时](Swiftmony/Runtime/Arm64) 从只读分区镜像加载程序，支持指令解释执行，在 iOS 允许时自动启用 JIT 编译。[虚拟内核](Swiftmony/Runtime/Kernel) 处理 Linux 系统调用、进程与线程调度、内存管理和 Binder 通信。

[鸿蒙侧驱动](Drivers) 把显示、视频和输入设备接入 [iOS 端实现](Swiftmony/Runtime/Devices)。鸿蒙的显示合成器生成每一帧画面，Core Animation 负责显示，UIKit 将触摸事件传回鸿蒙。使用 Apple 芯片的 Mac 可[为模拟器启用 Metal](docs/building.md#enable-metal-in-simulator)，让 GPU 执行鸿蒙的 GLES 命令。

## 致谢与许可

Swiftmony 是基于 [Droidmony](https://github.com/NarYuki/Droidmony)、[arm64emu-user](https://github.com/sylirre/arm64emu-user) 和 [OpenHarmony](https://github.com/openharmony) 开发的独立项目。固件由用户自行提供。

项目采用 [GNU AGPL v3.0](LICENSE) 许可。各组件的许可和来源见[第三方声明](Swiftmony/Licenses/Projects.txt)。

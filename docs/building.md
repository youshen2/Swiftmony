# Building Swiftmony

Use Xcode 27.3 on an Apple silicon Mac. The iOS deployment target is 17.0. The [Xcode project](../Swiftmony.xcodeproj) includes the ARM64 runtime and the compiled [guest drivers](../Drivers/Images).

## Run the app

1. Open `Swiftmony.xcodeproj`, choose **Swiftmony** and select an iPhone or iPad destination. For a physical device, choose your development team under **Signing & Capabilities** and set a unique bundle identifier.
2. Run the app with signing enabled so it can use the Keychain. Select **Release** in the scheme for longer sessions. The interpreter works without JIT permissions.
3. Select a model to download its update or use **从文件导入** (Import from Files) to open a full HOTA ZIP. Use firmware you trust and are authorized to run. The installer checks partition data against the digests inside the package.
4. Keep the app in the foreground through extraction and the first boot. Allow room for the ZIP, the extracted images and user data. For example, the Pura 70 Pro+ needs about 7.1 GB for the download and 8 GB for its images.

Debug builds keep Swift unoptimized and compile the native runtime at `-O1`. The compiler can reorder statements and omit local variables. For instruction-by-instruction C or C++ debugging, set `GCC_OPTIMIZATION_LEVEL` to `0` for Debug.

To build the simulator app from the project root, run

```sh
xcodebuild -project Swiftmony.xcodeproj -scheme Swiftmony \
  -configuration Release -destination 'generic/platform=iOS Simulator' build
```

## Enable Metal in Simulator

On Apple silicon, run this once from the project root, then reopen the project and select **Release**.

```sh
python3 scripts/install-angle.py
```

The script installs [ANGLE 2.1.28252](https://github.com/EdgeFirstAI/angle-package/releases/tag/v2.1.28252) and its matching headers under `build/angle`. It checks SHA-256 hashes and verifies the simulator frameworks before enabling them. Xcode embeds these frameworks only for iOS Simulator. The guest still renders GLES 3 commands at 720 × 1560. ANGLE runs them through Metal and transfers the result through a pixel buffer.

Once the guest creates a graphics context, open **运行状态** (Status) and check **图形后端** (Graphics backend). With this setup it reads **Metal (ANGLE)**. **ARM64 执行方式** (ARM64 execution) shows whether the runtime is using JIT or the interpreter.

For a clean checkout or a physical device, Xcode uses the built-in OpenGL ES implementation. To switch back in Simulator, delete `build/angle/Enabled.xcconfig`, reopen Xcode and choose **Product → Clean Build Folder** before rebuilding.

## Start a container

Open a container and select **启动系统** (Start system). To allow public internet access, turn on **允许系统联网** before starting. Networking is off by default. When enabled, the firmware and its apps can send device identifiers and diagnostics. The virtual Ethernet adapter filters local addresses. DNS uses the system resolver, falling back to Cloudflare DNS over HTTPS when only benchmark addresses in `198.18.0.0/15` are returned.

Use **Stop** in the bottom toolbar and wait for saving to finish. The app compresses and encrypts the writable system data with Apple Encrypted Archive and replaces the previous archive atomically. The key is tied to the device. Forcing the app to quit loses changes since the last save. Deleting a container deletes its archive and key.

For a standalone command, open **命令行** (Shell) and enter `uname -a` or `ls /system/bin | grep ^init`. Each invocation starts a fresh process environment.

## Run the virtual kernel tests

On an Apple silicon Mac, set `FIRMWARE` to a directory containing the extracted `system.img` and run this command from the project root.

```sh
make -j6 -f Tests/Makefile test FIRMWARE="/path/to/partitions"
```

The tests call the ARM64 syscall dispatcher with guest registers and mapped memory. Each case gets a fresh virtual kernel. The partition images stay read-only and the tests use temporary guest data independent of the container archive.

## Rebuild the guest drivers

This step is only needed for driver development. Install Clang, Clang++, LLD (`ld.lld`), Python 3, curl, tar and the OpenSSL 3.6 headers. Set `OPENSSL_INCLUDE` to the directory containing `openssl/evp.h` if it is outside `/opt/homebrew/opt/openssl@3/include`.

```sh
sh Drivers/build.sh
python3 Drivers/Software/build.py
```

The shell script builds the buffer allocator, display compositor, graphics bridge and video decoder. The Python script downloads and checks the pinned archives in [sources.lock](../Drivers/Software/sources.lock), generates HDF interfaces and builds the audio output adapter and software providers. Pass `--cache PATH` to reuse source archives or `--output PATH` to inspect the generated objects in a separate directory. Rebuild the Xcode target to embed the updated drivers.

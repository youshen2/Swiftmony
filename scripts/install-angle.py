#!/usr/bin/env python3
"""Install the Metal renderer for Apple silicon iOS simulators."""
import hashlib
from pathlib import Path
import subprocess
import tempfile

version = "v2.1.28252"
source = "https://raw.githubusercontent.com/google/angle/c053bf85793bbb83016b1196d04e5df3594b9bcc"
release = f"https://github.com/EdgeFirstAI/angle-package/releases/download/{version}"
archive_hash = "59e4b1f68956c92441cde4dca0e9eb1a835bbccd107cefdd1d3d3d60e27410be"
files = {
    "LICENSE": "bf4da21bd20bcfb5b60b7ecc67fa864a79be049e21d6178076887f178dd6c71a",
    "include/EGL/egl.h": "b9669499729432653659b99ec9e92f3defed9207c480ec7926024f424e693f9a",
    "include/EGL/eglplatform.h": "b748729767798d85ecf8e1923552879328a76d572327b641ce737549b391cc9c",
    "include/GLES3/gl3.h": "b56feb7c5a1de8ed0be161fa5205900f24d15d16fe72005ef68d236c3c39982d",
    "include/GLES3/gl3platform.h": "a9e060dae5a2b11c5a889b679692b7089a10a7e03ebfbb6cf28217f6e322fb08",
    "include/KHR/khrplatform.h": "e206a6931f98ffe1c5c7ece69c4f94bbe1c9279243f40cbe7782848a0d3fa2de",
}


def download(url, target, checksum):
    target.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run(["curl", "--proto", "=https", "-fsSL", "--retry", "2", url, "-o", target], check=True)
    if hashlib.sha256(target.read_bytes()).hexdigest() != checksum:
        raise SystemExit(f"Checksum mismatch for {url}")


root = Path(__file__).resolve().parents[1] / "build/angle"
root.mkdir(parents=True, exist_ok=True)
with tempfile.TemporaryDirectory(dir=root) as temp:
    stage = Path(temp)
    archive = stage / "angle.zip"
    download(f"{release}/angle-xcframeworks-{version}.zip", archive, archive_hash)
    subprocess.run(["ditto", "-xk", archive, stage], check=True)
    for path, digest in files.items():
        download(f"{source}/{path}", stage / path, digest)
    for name in ("EGL", "GLESv2"):
        framework = stage / f"dist/{name}.xcframework/ios-arm64-simulator/lib{name}.framework"
        subprocess.run(["codesign", "--verify", "--strict", framework], check=True)
        subprocess.run(["ditto", framework, root / "Frameworks" / framework.name], check=True)
    subprocess.run(["ditto", stage / "include", root / "include"], check=True)
    (stage / "LICENSE").replace(root / "ANGLE-LICENSE.txt")
    paths = ["ANGLE-LICENSE.txt", "Frameworks"]
    paths += [str(p.relative_to(root)) for p in sorted((root / "Frameworks").rglob("*"))]
    for name, base in (
        ("Inputs", "$(SM_ANGLE_INPUT)"),
        ("Outputs", "$(TARGET_BUILD_DIR)/$(UNLOCALIZED_RESOURCES_FOLDER_PATH)"),
    ):
        (root / f"{name}.xcfilelist").write_text("".join(f"{base}/{path}\n" for path in paths))
    (root / "Enabled.xcconfig").write_text(
        "SM_ANGLE[sdk=iphonesimulator*] = YES\n"
        "SM_ANGLE_INPUTS[sdk=iphonesimulator*] = $(SM_ANGLE_INPUT)/Inputs.xcfilelist\n"
        "SM_ANGLE_OUTPUTS[sdk=iphonesimulator*] = $(SM_ANGLE_INPUT)/Outputs.xcfilelist\n"
        "SM_ANGLE_INPUT[sdk=iphonesimulator*] = $(SRCROOT)/build/angle\n"
        'HEADER_SEARCH_PATHS[sdk=iphonesimulator*] = $(inherited) "$(SM_ANGLE_INPUT)/include"\n'
        'FRAMEWORK_SEARCH_PATHS[sdk=iphonesimulator*] = $(inherited) "$(SM_ANGLE_INPUT)/Frameworks"\n'
        "GCC_PREPROCESSOR_DEFINITIONS[sdk=iphonesimulator*] = $(inherited) SWIFTMONY_ANGLE=1\n"
        "OTHER_LDFLAGS[sdk=iphonesimulator*] = $(inherited) -framework libEGL -framework libGLESv2\n"
    )
print(f"ANGLE {version} is ready. Reopen the project and run a Release build in Simulator.")

#!/bin/sh
# Rebuild the freestanding OHOS shared libraries embedded as guest data.
set -eu
cd "$(dirname "$0")"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
mkdir -p Images
# The linker needs the guest SONAMEs only. All symbols resolve against the
# firmware at runtime. No vendor object files are used to build the images.
printf '.text\n' | clang -target aarch64-linux-musl -x assembler -c -o "$work/empty.o" -
for name in libc.so libc++.so libsurface.z.so libboard_buffer_helpers.z.so; do
    ld.lld -shared -soname "$name" "$work/empty.o" -o "$work/$name"
done
build_driver() {
    clang++ -target aarch64-linux-musl -std=c++20 -ffreestanding -fno-exceptions -fno-rtti \
        -fno-sized-deallocation -fno-stack-protector -fno-threadsafe-statics -fvisibility=hidden \
        -fPIC "${4:--Oz}" -Wall -Wextra -nostdinc -c "$1.cpp" -o "$work/$1.o"
    ld.lld -shared -s -Bsymbolic -z now -z max-page-size=4096 --hash-style=both --build-id=sha1 \
        -soname "$2" "$work/$1.o" --no-as-needed "$work/libc++.so" "$work/libc.so" ${3:+"$work/$3"} -o "Images/$1.elf"
}
build_driver Allocator libdisplay_buffer_vdi_impl.z.so libboard_buffer_helpers.z.so
build_driver Composer libdisplay_composer_vdi_impl.z.so
build_driver Graphics libEGL_impl.so libsurface.z.so -O2
build_driver Video libOMX_Core.z.so

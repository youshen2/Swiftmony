#!/usr/bin/env python3
"""Cross-compile OpenHarmony software HDI providers for the virtual device.

The build takes place in a separate directory. Only AArch64 guest objects
are placed in Drivers/Images. No firmware files are used at build time.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import hashlib
import os
import shutil
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
IMAGES = HERE.parent / "Images"
JOBS = min(6, os.cpu_count() or 2)
CLANG = "clang"
LINK = "ld.lld"
CUTIL = Path("third_party_bounds_checking_function")
HDF = Path("drivers_hdf_core")
HGEN = HDF / "framework/tools/hdi-gen"
DROID = Path("Droidmony/chip")


def run(*cmd, **kwargs):
    subprocess.run(list(map(str,cmd)), check=True, **kwargs)


def compile_objects(folder, sources, flags, cppflags):
    folder = Path(folder)
    folder.mkdir(parents=True,exist_ok=True)
    def compile_one(source):
        source = Path(source)
        cxx = source.suffix != ".c"
        out = folder / (source.name+"-"+hashlib.sha256(str(source).encode()).hexdigest()[:10]+".o")
        cmd = ["clang++" if cxx else CLANG, *flags, *(cppflags if cxx else []), "-c", source,"-o",out]
        stamp = out.with_suffix(".args")
        args = " ".join(map(str,cmd))
        if not out.exists() or source.stat().st_mtime_ns > out.stat().st_mtime_ns or not stamp.is_file() or stamp.read_text()!=args:
            run(*cmd)
            stamp.write_text(args)
        return out
    with ThreadPoolExecutor(JOBS) as pool:
        return list(pool.map(compile_one,sorted(sources)))


def generate_headers():
    print("Compiling OpenHarmony hdi-gen",flush=True)
    source = [f for f in HGEN.rglob("*.cpp") if "test" not in f.parts]
    source += list((CUTIL/"src").glob("*.c"))
    objects = compile_objects("obj/host",source,
        ["-O1","-w",f"-I{CUTIL}/include",f"-I{HGEN}"],
        ["-std=c++17","-include","cstdint","-include","cstring"])
    tool = Path("obj/hdi-gen").absolute()
    run("clang++",*objects,"-o",tool)
    out = Path("gen").absolute()
    out.mkdir(exist_ok=True)
    root = Path("drivers_interface")
    for spec in ("user_auth/v4_1","user_auth/v4_0","pin_auth/v3_0"):
        for idl in sorted((root/spec).glob("*.idl")):
            run(tool,"-c",idl.relative_to(root),"-d",out,"-r","ohos.hdi:.","-m","passthrough","-l","cpp",cwd=root)


def link_stubs():
    """Use public import names to build import tables, never ship these stubs."""
    dest = Path("obj/abi")
    dest.mkdir(exist_ok=True,parents=True)
    names = {"ld-musl-aarch64.so.1":[("o","__stack_chk_guard"),("f","__stack_chk_fail"),("f","ioctl"),
                                      ("f","dlopen"),("f","dlsym"),("f","memcmp"),("f","pthread_once"),
                                      ("f","calloc"),("f","strdup"),("f","strcmp"),("f","clock_nanosleep")]}
    for line in (DROID/"names.txt").read_text().splitlines():
        if not line or line.startswith("#"):
            continue
        library,kind,name = line.split()
        names.setdefault(library,[]).append((kind,name))
    for library,entries in names.items():
        asm = dest/(library+".S")
        with asm.open("w") as output:
            for kind,name in entries:
                if kind == "f":
                    print(f".text\n.globl {name}\n.type {name},%function\n{name}: ret",file=output)
                else:
                    print(f".data\n.globl {name}\n.type {name},%object\n{name}: .quad 0",file=output)
        soname = "libc.so" if library == "ld-musl-aarch64.so.1" else library
        run(CLANG,"--target=aarch64-linux-musl","-c",asm,"-o",asm.with_suffix(".o"))
        run(LINK,"-shared","-soname",soname,asm.with_suffix(".o"),"-o",dest/library)


def guest_flags():
    resource = subprocess.check_output([CLANG,"-print-resource-dir"],text=True).strip()
    flags = ["--target=aarch64-linux-musl","-march=armv8-a","-mno-outline-atomics","-O2","-fPIC",
             "-ffunction-sections","-fdata-sections","-fno-emulated-tls","-nostdinc",
             "-Wno-deprecated-declarations","-Wno-unused-command-line-argument","-DOPENSSL_SUPPRESS_DEPRECATED",
             "-fstack-protector-strong","-fno-ident",f"-I{DROID}/inc",f"-I{CUTIL}/include",
             "-Ihiviewdfx_hilog/interfaces/native/innerkits/include",
             "-I"+os.environ.get("OPENSSL_INCLUDE","/opt/homebrew/opt/openssl@3/include")]
    for path in [Path(resource)/"include", "include","musl/arch/aarch64","musl/arch/generic","musl/include"]:
        flags += ["-isystem",path]
    return flags


def link_guest(objects,soname,image,exports,libs):
    version = Path("obj")/(image+".map")
    version.write_text("{ global: "+exports+"; local: *; };\n")
    run(LINK,"-shared","-s","-soname",soname,"--version-script",version,"--gc-sections","--eh-frame-hdr",
        "--no-undefined","-z","max-page-size=4096","-z","relro","-z","now","-z","noexecstack",
        *objects,*[Path("obj/abi")/lib for lib in libs.split()],"obj/abi/ld-musl-aarch64.so.1","-o",Path("obj")/(image+".elf"))


def build_auth(name):
    root = Path("drivers_peripheral")/name
    service = root/"hdi_service"
    inc = [Path("commonlibrary_c_utils/base/include"),HDF/"interfaces/inner_api/hdi",
           HDF/"interfaces/inner_api/utils",HDF/"interfaces/inner_api/osal/shared",Path("gen"),Path("gen")/name]
    inc += sorted({h.parent for d in [service,root/"common"] for h in d.rglob("*.h")})
    flags = guest_flags() + ["-include",DROID/"inc/hdf_types.h"] + [f"-I{d}" for d in inc]
    cppflags = ["-std=c++17","-Wno-c++11-narrowing","-D_LIBCPP_HAS_NO_VENDOR_AVAILABILITY_ANNOTATIONS",
                "-D_LIBCPP_DISABLE_AVAILABILITY","-Ilibcxx/include"]
    sources = [f for f in service.rglob("*") if f.suffix in (".c",".cpp") and
               not f.name.endswith(("driver.cpp","token_key.c"))]
    if name == "user_auth":
        sources += [HERE/"Token.c",DROID/"user_auth_tee.cpp"]
    sources.append(HERE/"RefBase.c")
    objects = compile_objects("obj/"+name,sources,flags,cppflags)
    libs = "libcrypto_openssl.z.so libsec_shared.z.so libutils.z.so libc++.so libbegetutil.z.so libhilog.so"
    if name == "user_auth":
        link_guest(objects,"libuser_auth_tee.z.so","UserDevice","user_auth_tee",libs)
        link_guest(objects,"libuser_auth_interface_service_4.1.z.so","UserAuth","UserAuthInterfaceImplGetInstance",libs)
    else:
        link_guest(objects,"libpin_auth_interface_service_3.0.z.so","PinAuth","PinAuthInterfaceImplGetInstance",libs)


def build_keystore():
    root = Path("security_huks")
    framework = root/"frameworks/huks_standard/main"
    engine = root/"services/huks_standard/huks_engine/main"
    service = root/"services/huks_standard/huks_service/main"
    include = [root/"interfaces/inner_api",framework,engine,root/"utils",service/"core",service/"hks_storage"]
    headers = {p.parent for d in include for p in d.rglob("*.h")
               if not any(key in str(p) for key in ("mbedtls","test","lite"))}
    flags = guest_flags() + [f"-I{p}" for p in sorted(headers)]
    flags += ["-DHKS_KEY_VERSION=3","-DL2_STANDARD","-D_HARDWARE_ROOT_KEY_","-D_HUKS_LOG_ENABLE_",
              "-DHKS_ENABLE_UPGRADE_KEY","-DHKS_CHANGE_DERIVE_KEY_ALG_TO_HKDF","-DHKS_SUPPORT_USER_AUTH_ACCESS_CONTROL",
              "-DHKS_CORE_ENABLE_HDI_DRIVER",'-DHKS_CONFIG_KEY_STORE_PATH="/data/service/el1/public/huks_service"']
    sources = [p for p in (engine/"core/src").glob("*.c") if "lite" not in p.name and p.name != "hks_keyblob.c"]
    sources += list((framework/"crypto_engine/openssl/src").glob("*.c"))
    sources += [framework/"crypto_engine/crypto_common/src/hks_core_ability.c",HERE/"KeyStore.c",DROID/"useriam_types.c"]
    for name in ("ability","base_check","check_paramset","common_check","crypto_adapter","error_msg",
                 "param","tags_type_manager","errcode_adapter"):
        sources.append(framework/f"common/src/hks_{name}.c")
    for folder in (framework/"os_dependency/posix",framework/"os_dependency/sysinfo",
                   root/"utils/list",root/"utils/mutex",root/"utils/crypto_adapter"):
        sources.extend(p for p in folder.rglob("*.c") if not ("test" in str(p) or "_lite" in str(p)))
    # The stock development board uses fixed example keys. Bind this board to its
    # own fresh per-boot key provider. All HUKS validation stays in the engine.
    content = (engine/"core/src/hks_keyblob.c").read_text()
    begin = content.index("#ifndef HKS_SUPPORT_GET_AT_KEY")
    marker = "#endif /* HKS_SUPPORT_GET_AT_KEY */"
    end = content.index(marker,begin)+len(marker)
    port = Path("obj/hks_keyblob.c")
    updated = content[:begin] + """
extern int32_t BoardTokenKey(struct HksAuthTokenKey *);
static int32_t GenerateAuthTokenKey(void) {
    return BoardTokenKey(&g_cachedAuthTokenKey);
}
""" + content[end:]
    if not port.exists() or port.read_text()!=updated:
        port.write_text(updated)
    objects = compile_objects("obj/huks",sources+[port],flags,[])
    link_guest(objects,"libhuks_ca_hdi.z.so","KeyStore","HuksHdi*; DistributeKeyHdi*",
               "libcrypto_openssl.z.so libsec_shared.z.so libhilog.so")


def build_transport():
    objects = compile_objects("obj/transport",[HERE/"Transport.c"],guest_flags(),[])
    link_guest(objects,"libteec.so","Transport","TEEC_*; tee_*; TeeSocket","")


def build_audio():
    flags = guest_flags() + ["-IDroidmony/drivers/audio"]
    cppflags = ["-std=c++17", "-fno-exceptions", "-fno-rtti", "-fvisibility=hidden"]
    objects = compile_objects("obj/audio", [HERE/"Audio.cpp"], flags, cppflags)
    link_guest(objects, "libaudio_primary_impl.z.so", "Audio",
               "AudioManagerCreateIfInstance; AudioManagerDestroyIfInstance", "")


def unpack_sources(cache):
    for row in (HERE / "sources.lock").read_text().splitlines():
        digest, archive, url = row.split()
        location = cache / archive
        if not location.is_file():
            print("Fetching", archive, flush=True)
            with tempfile.NamedTemporaryFile(dir=cache, delete=False) as tmp:
                partial = Path(tmp.name)
            try:
                run("curl","--proto","=https","--proto-redir","=https","--fail","--location",
                    "--silent","--show-error","--retry","2",url,"-o",partial)
                if hashlib.sha256(partial.read_bytes()).hexdigest() != digest:
                    raise ValueError("Source checksum mismatch: "+archive)
                partial.replace(location)
            finally:
                partial.unlink(missing_ok=True)
        elif hashlib.sha256(location.read_bytes()).hexdigest() != digest:
            raise ValueError("Source checksum mismatch: "+str(location))
        dest = Path(archive.split(".")[0])
        dest.mkdir()
        run("tar","-xf",location,"--strip-components=1","-C",dest)


def prepare_libc():
    bits=Path("include/bits")
    bits.mkdir(parents=True)
    with (bits/"alltypes.h").open("w") as header:
        run("sed","-f","musl/tools/mkalltypes.sed","musl/arch/aarch64/bits/alltypes.h.in",
            "musl/include/alltypes.h.in",stdout=header)
    syscalls=Path("musl/arch/aarch64/bits/syscall.h.in").read_text()
    aliases=[line.replace("__NR_","SYS_") for line in syscalls.splitlines() if "__NR_" in line]
    (bits/"syscall.h").write_text(syscalls+"\n".join(aliases)+"\n")


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cache",type=Path,help="Local directory of pinned source archives")
    parser.add_argument("--output",type=Path,default=IMAGES,help="Output directory for the guest images")
    args=parser.parse_args()
    cache=args.cache.resolve() if args.cache else None
    dest=args.output.resolve()
    for program in (CLANG,"clang++",LINK):
        if not shutil.which(program):
            parser.error(f"Missing {program} on PATH")
    openssl=os.environ.get("OPENSSL_INCLUDE","/opt/homebrew/opt/openssl@3/include")
    if not (Path(openssl)/"openssl/evp.h").is_file():
        parser.error("Set OPENSSL_INCLUDE to the directory containing OpenSSL 3.6 headers")
    os.environ["OPENSSL_INCLUDE"]=str(Path(openssl).resolve())
    with tempfile.TemporaryDirectory(prefix="swiftmony-drivers-") as work:
        cache=cache or Path(work)/"archives"
        cache.mkdir(parents=True,exist_ok=True)
        os.chdir(work)
        unpack_sources(cache)
        prepare_libc()
        generate_headers()
        link_stubs()
        build_auth("user_auth")
        build_auth("pin_auth")
        build_keystore()
        build_transport()
        build_audio()
        dest.mkdir(parents=True,exist_ok=True)
        for image in sorted(Path("obj").glob("*.elf")):
            shutil.copy2(image,dest/image.name)
            print(dest/image.name)


if __name__=="__main__":
    main()

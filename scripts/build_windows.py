"""Build the Windows x64 language server from a recursive checkout in an x64 MSVC developer prompt."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[1]
DEPS = (
    ("zlib", "https://github.com/madler/zlib.git", "v1.3.1", "51b7f2abdade71cd9bb0e7a373ef2610ec6f9daf"),
    ("zstd", "https://github.com/facebook/zstd.git", "v1.5.7", "f8745da6ff1ad1e7bab384bd1f9d742439278e99"),
)


def run(*args, env=None):
    subprocess.run([str(x) for x in args], check=True, env=env)


def configure(source, build, *options, env=None):
    compiler = shutil.which("cl.exe")
    run("cmake", "-S", source, "-B", build, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release",
        f"-DCMAKE_C_COMPILER={compiler}", f"-DCMAKE_CXX_COMPILER={compiler}",
        "-DCMAKE_POLICY_DEFAULT_CMP0091=NEW", "-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded",
        *options, env=env)


def build_dependencies(build, jobs):
    prefix = build / "sdk-deps"
    for name, url, tag, commit in DEPS:
        checkout = build / "sources" / name
        if not checkout.exists():
            checkout.parent.mkdir(parents=True, exist_ok=True)
            run("git", "clone", "--quiet", "--depth", "1", "--branch", tag, url, checkout)
        actual = subprocess.check_output(["git", "-C", str(checkout), "rev-parse", "HEAD"], text=True).strip()
        if actual != commit:
            raise SystemExit(f"Unexpected {name} revision {actual} in {checkout}")
        if name == "zlib":
            source = checkout
            options = ["-DZLIB_BUILD_EXAMPLES=OFF"]
        else:
            source = checkout / "build" / "cmake"
            options = ["-DZSTD_BUILD_SHARED=OFF", "-DZSTD_BUILD_PROGRAMS=OFF", "-DZSTD_BUILD_TESTS=OFF",
                       "-DZSTD_USE_STATIC_RUNTIME=ON"]
        directory = build / (name + "-build")
        configure(source, directory, f"-DCMAKE_INSTALL_PREFIX={prefix}", *options)
        run("cmake", "--build", directory, "--target", "install", "--parallel", jobs)
    return prefix


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--llvm", type=Path, required=True, help="Extracted LLVM 23.1.1 Windows x64 developer SDK")
    parser.add_argument("--build-dir", type=Path, default=ROOT / "out" / "windows")
    parser.add_argument("--deps", type=Path, help="Use an existing static-CRT zlib and zstd installation")
    parser.add_argument("--standalone", action="store_true", help="Also build the standalone cpfe and cpfe-cp tools")
    parser.add_argument("--jobs", type=int, default=min(8, os.cpu_count() or 1))
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error("--jobs must be positive")
    if os.name != "nt" or not shutil.which("cl") or not os.environ.get("INCLUDE"):
        parser.error("Use an x64 Visual Studio developer prompt with the C++ workload and Windows SDK")
    if os.environ.get("VSCMD_ARG_TGT_ARCH", "x64").lower() not in ("x64", "amd64"):
        parser.error("Build the host tools from the x64 developer prompt")
    llvm, build = args.llvm.resolve(), args.build_dir.resolve()
    for path in ["bin/clang.exe", "bin/libclang.dll", "include/clang-c/Index.h", "lib/cmake/clang/ClangConfig.cmake"]:
        if not (llvm / path).is_file():
            parser.error(f"Missing SDK file {llvm / path}")
    version = subprocess.check_output([str(llvm / "bin/clang.exe"), "-dumpversion"], text=True).strip()
    if version != "23.1.1":
        parser.error(f"This configuration uses LLVM 23.1.1, found {version}")
    for path in ["compiler/src/cfe.c", "softfloat/build/Win64-MSVC/CMakeLists.txt", "lz4/lib/lz4.c",
                 "rapidjson/include/rapidjson/document.h"]:
        if not (ROOT / "third_party" / path).is_file():
            parser.error("Initialize the dependency checkouts with git submodule update --init")
    deps = args.deps.resolve() if args.deps else build_dependencies(build, args.jobs)
    zlib = next((deps / "lib" / n for n in ["zlibstatic.lib", "zs.lib", "zlib.lib"]
                 if (deps / "lib" / n).is_file()), None)
    if not zlib:
        parser.error(f"Missing static zlib library in {deps / 'lib'}")
    configure(ROOT, build, f"-DLLVM_DIR={llvm}/lib/cmake/llvm", f"-DClang_DIR={llvm}/lib/cmake/clang",
              f"-DEDGLS_CLANG_C_INCLUDE={llvm}/include", f"-DEDGLS_SYNTAX_LIBRARY={llvm}/bin/libclang.dll",
              f"-DEDG_HOST_CLANG={llvm}/bin/clang.exe", f"-DCMAKE_PREFIX_PATH={deps}",
              f"-DZLIB_LIBRARY_RELEASE={zlib}", "-DCMAKE_FIND_PACKAGE_PREFER_CONFIG=ON",
              "-DUSE_SYSTEM_RAPIDJSON=OFF", "-DEDGLS_REQUIRE_FOCUSED_HOVER=ON")
    run("cmake", "--build", build, "--target", "edgls", "--parallel", args.jobs)
    if args.standalone:
        env = dict(os.environ, EDG_SOFTFLOAT_INCLUDE_PATH=str(ROOT / "third_party/softfloat/source/include"),
                   EDG_SOFTFLOAT_LIB_PATH=str(build / "edg/softfloat/softfloat.lib"))
        directory = build / "standalone"
        configure(ROOT / "third_party/compiler", directory, "-DEDG_MACRO_CONF=windows-msvc-release",
                  "-DCMAKE_CXX_FLAGS=/DTHREAD_LOCAL=__declspec(thread)", env=env)
        run("cmake", "--build", directory, "--target", "cpfe", "cpfe-cp", "--parallel", args.jobs, env=env)
    print(build / "edgls.exe")


if __name__ == "__main__":
    main()

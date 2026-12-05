# edgls

edgls is a C/C++ language server built on the [EDG C/C++ front end](https://github.com/edgcpp/compiler).
It is a fork of [ccls](https://github.com/MaskRay/ccls) with the clang-based parts replaced:
the indexer, diagnostics, compile command handling, code completion, signature help, and formatting.
The index database, the pipeline, and the LSP request handlers are ccls's, so clients and
editor plugins written for ccls (including the `$ccls/*` extensions) work unchanged.

Features:

  * definition/references, declaration, implementation, type definition
  * hover with documentation comments
  * call, inheritance, and member hierarchies (`$ccls/call`, `$ccls/inheritance`, `$ccls/member`, `$ccls/vars`)
  * document and workspace symbols, folding ranges, semantic highlighting, preprocessor skipped regions
  * rename
  * diagnostics from the EDG front end, updated as you type
  * code completion and signature help (index-based; see below)
  * formatting via the `clang-format` executable

## How it works

EDG is built as a callable, multi-threaded library (`MAKE_FRONT_END_CALLABLE`, `MULTIPLE_THREAD_COMPILATION`).
edgls supplies the back end (`back_end()`), so each translation unit is parsed by `edg_main` on an indexer thread.

* **References.** The front end records every declaration and reference of a symbol for its cross-reference
  output (`--xref`). The compiler submodule exposes these records
  through a callback, including references in uninstantiated template bodies, implicit constructor/destructor
  calls, and macro uses.
* **Entities.** At the end of the translation unit, referenced entities are described from the IL: names,
  types, bases, overridden virtual functions, fields and their offsets. Template instances (`S<int>::get`)
  are mapped to the prototype instantiation of their template (`S<T>::get`), the way clang maps
  specializations to their patterns. Front end symbols of closed scopes may be freed by then, so this step
  uses only the IL, which stays valid for the back end.
* **Extents** come from the IL's declaration position supplements and the function-scope memory regions.
* **Diagnostics** use `--output_mode sarif`.
* **Compile commands.** The server handles GCC, Clang, clang-cl and MSVC compile commands. edgls queries the
  compiler (`-E -v -dM`) once per compiler and target to obtain its system include directories, version, and
  predefined macros, and runs the front end in the corresponding GNU or clang emulation mode.

`src/edg/` is the only code that includes EDG headers; the rest of the code base sees the plain C++ interface
in `src/edg/edg.hh`.

## Windows build and editor setup

This branch builds the Windows x64 language server and optionally the standalone EDG front ends.
The git submodules pin the compiler with its integration hooks, Berkeley SoftFloat with its MSVC build, LZ4, and RapidJSON. Each editor process can reuse the same disk-backed index. Unsaved buffers stay in the process that owns them.

1. Install Git, Visual Studio with the C++ desktop workload and Windows SDK, CMake 3.24 or newer, Ninja, and Python 3. Use Node.js and npm for the optional VS Code client.
2. Extract the **full LLVM 23.1.1 Windows x64 developer archive**. It contains the matching Clang headers, libraries, driver, and DLL necessary for native PCH previews. Its SHA-256 is `c54ac8146b420fe72e11e6fdd56498d6818011ad23267196b6ab37b5ac9264c3`. [LLVM SDK archive](https://github.com/llvm/llvm-project/releases/download/llvmorg-23.1.1/clang%2Bllvm-23.1.1-x86_64-pc-windows-msvc.tar.xz)
3. In an **x64 Native Tools Command Prompt**, run the following. Set `LLVM_SDK` to the extracted directory that contains `bin` and `include`.

```bat
git clone --branch windows-ide --depth 1 --recurse-submodules --shallow-submodules https://github.com/enginelesscc/edgls.git
cd edgls
set "LLVM_SDK=C:\SDKs\LLVM-23.1.1"
python scripts\build_windows.py --llvm "%LLVM_SDK%" --standalone
```

The script builds pinned zlib 1.3.1 and Zstandard 1.5.7 with the static MSVC runtime, then configures the Release server with the focused Clang preprocessor enabled. Omit `--standalone` for a server-only build. The server is `out/windows/edgls.exe`. The optional front ends are under `out/windows/standalone/bin`. Keep the LLVM SDK and the build's `edg/base` directory available at run time.

### Non-unity compile commands

Open a developer prompt for the **target architecture** of the code you want to edit. Use the x64-host/x86-target prompt for a Win32 project. The server itself remains x64. From a CMake project root, substitute the absolute path of this checkout for `EDGLS_ROOT`. This example uses a Win32 target and an isolated build directory.

```bat
set "EDGLS_ROOT=C:\src\edgls"
set "PATH=%LLVM_SDK%\bin;%PATH%"
cmake -S . -B build-ide -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl -DCMAKE_C_COMPILER_TARGET=i686-pc-windows-msvc -DCMAKE_CXX_COMPILER_TARGET=i686-pc-windows-msvc -DCMAKE_EXPORT_COMPILE_COMMANDS=ON -DCMAKE_UNITY_BUILD=OFF "-DCMAKE_PROJECT_TOP_LEVEL_INCLUDES=%EDGLS_ROOT%/cmake/NonUnity.cmake"
cmake --build build-ide
```

For x64 code use `x86_64-pc-windows-msvc`. Include the project's own toolchain and configuration options. The build supplies generated headers and the native PCH. The CMake include also turns off unity compilation for targets that enable it explicitly.

### VS Code

From the checkout, install the locked client dependencies and package the extension locally.

```bat
cd editors\vscode
npm ci --ignore-scripts
npm run package
code --install-extension edg-language-client-0.0.4.vsix
```

Start VS Code with the target developer environment. A separate instance started with `code --user-data-dir "%TEMP%\edgls-vscode" .` will inherit that prompt's environment even if another instance is open. Set the following in the workspace settings. Relative directories resolve against the first workspace folder.

```json
{
  "edg.enabled": true,
  "edg.command": "C:/src/edgls/out/windows/edgls.exe",
  "edg.compilationDatabaseDirectory": "build-ide",
  "edg.cacheDirectory": ".edgls-cache"
}
```

The client sends focus notifications and enables staged semantic colors, hover and type information, indexing on change, and delayed EDG diagnostics. It reserves one worker for interactive requests and one for background indexing. With another LSP client, use the initialization options in [the client source](editors/vscode/extension.js).

### Check the build

From the checkout in an x64-host/x86-target developer prompt with the matching LLVM SDK on PATH, run the synthetic regressions. The PCH test builds a small project, edits a shared header in memory, checks the newly inferred type in an open source, and prints each hover time. Times depend on the machine.

```bat
set "PATH=%LLVM_SDK%\bin;%PATH%"
python tests\pch_hover.py out\windows\edgls.exe
python tests\lsp_smoke.py --abi --dependent-constinit --server=out\windows\edgls.exe
python tests\cache_probe.py out\windows\edgls.exe --long-path
python tests\diagnostic_debounce_probe.py out\windows\edgls.exe
```

### Other CMake builds

Use a recursive checkout and provide `LLVM_DIR` to CMake. The default `EDG_SOURCE_DIR` is the pinned compiler submodule. The build reads its patched sources directly. The ordinary EDG index remains available when the optional Clang preview SDK is absent. The upstream index test driver is `edgls -test-index`.

## Configuration

EDGLS accepts ccls initialization options. The client also configures the staged indexer and interactive worker count.

* `edg.baseDir`: the EDG base directory containing `lib/predefined_macros.txt`, used when the compiler of a
  compile command cannot be queried. Defaults to a directory generated at build time from the host compilers.
  Otherwise the compiler's predefined macros are written to `$XDG_CACHE_HOME/edgls/`.

`cache.directory` defaults to `.edgls-cache` so that the index files of ccls and edgls, which use different
USRs, are not mixed.

`clang.excludeArgs`, `clang.extraArgs`, `clang.prependArgs`, and `clang.pathMappings` apply to compile commands
as in ccls.

## Limitations

* Code completion and signature help are computed from the index rather than by the front end: members of
  the declared type of a variable, of a class or namespace before `::`, and names visible in the enclosing
  function, class, and globally. Expressions whose type is not recorded in the index (e.g. the result of a
  call through a template) are not completed.
* Objective-C is not supported.
* There are no fix-its or code actions.
* Template members are displayed with the template parameters of the prototype instantiation, e.g.
  `int S<T>::get()`.
* Windows analysis supports x86 and x64. Other targets depend on the configuration used to build the EDG front end.
* Response files (`@file`) in compile commands are expanded; `compile_flags.txt` is not supported.
* Memory usage per translation unit is higher than clang's for template-heavy code; lower `index.threads` if
  needed.

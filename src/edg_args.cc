// Copyright 2026 edgls Authors
// SPDX-License-Identifier: Apache-2.0

#include "edg_args.hh"

#include "log.hh"
#include "project.hh"
#include "utils.hh"

#include <llvm/ADT/StringRef.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/Path.h>
#include <llvm/Support/Program.h>
#include <llvm/Support/xxhash.h>

#include <llvm/Support/raw_ostream.h>

#include <map>
#include <mutex>
#include <optional>

using namespace llvm;

namespace ccls {
namespace {
// What the front end needs to emulate a compiler: its system include
// directories, version, and default language standard.
struct CompilerInfo {
  bool ok = false;
  bool clang = false;
  bool msvc = false;
  int microsoft_version = 0;
  long microsoft_full_version = 0;
  bool target_x86 = false;
  bool target_x64 = false;
  bool target_windows = false;
  const char *windows_cross_target = nullptr;
  const char *linux_cross_target = nullptr;
  bool defines_stdc = false;
  int x86_arch = 0;
  int x86_fp = 0;
  int gnu_version = 0;
  int clang_version = 0;
  long cplusplus = 0;
  long stdc_version = 0;
  std::vector<std::string> system_dirs;
  // An EDG base directory whose predefined macro file has the compiler's
  // predefined macros.
  std::string edg_base;
};

std::mutex compiler_mutex;
std::map<std::vector<std::string>, CompilerInfo> compiler_cache;

std::optional<std::string> runAndCapture(StringRef program, ArrayRef<StringRef> argv, bool want_stderr) {
  SmallString<128> in, out;
  if (sys::fs::createTemporaryFile("edgls-compiler", "out", out))
    return std::nullopt;
  std::optional<StringRef> redirects[3] = {StringRef(""), StringRef(""), StringRef("")};
  redirects[want_stderr ? 2 : 1] = StringRef(out);
  std::string err;
  int rc = sys::ExecuteAndWait(program, argv, std::nullopt, redirects, 30, 0, &err);
  std::optional<std::string> ret;
  if (rc == 0)
    if (auto buf = MemoryBuffer::getFile(out))
      ret = (*buf)->getBuffer().str();
  sys::fs::remove(out);
  return ret;
}

#ifdef _WIN32
CompilerInfo queryMsvcCompiler(const std::string &compiler) {
  CompilerInfo info;
  info.msvc = true;
  info.target_windows = true;
  auto program = sys::findProgramByName(compiler);
  if (!program)
    return info;
  int fd;
  SmallString<128> source;
  if (sys::fs::createTemporaryFile("edgls-msvc", "c", fd, source))
    return info;
  {
    raw_fd_ostream os(fd, true);
    os << "EDG_MSVERSION _MSC_VER _MSC_FULL_VER\n"
          "#if defined(_M_IX86)\nEDG_ARCH_X86 _M_IX86\n"
          "#elif defined(_M_X64)\nEDG_ARCH_X64\n#endif\n"
          "#if defined(_M_IX86_FP)\nEDG_X86_FP _M_IX86_FP\n#endif\n";
  }
  std::vector<StringRef> args{*program, "/nologo", "/EP", "/TC", source};
  auto output = runAndCapture(*program, args, false);
  sys::fs::remove(source);
  if (!output)
    return info;
  SmallVector<StringRef, 8> lines;
  StringRef(*output).split(lines, '\n');
  for (StringRef line : lines) {
    line = line.trim();
    if (line.consume_front("EDG_MSVERSION ")) {
      auto [version, full] = line.trim().split(' ');
      if (version.getAsInteger(10, info.microsoft_version) ||
          full.trim().getAsInteger(10, info.microsoft_full_version))
        return info;
    } else if (line.consume_front("EDG_ARCH_X86 ")) {
      info.target_x86 = true;
      (void)line.trim().getAsInteger(10, info.x86_arch);
    } else if (line == "EDG_ARCH_X64") {
      info.target_x64 = true;
    } else if (line.consume_front("EDG_X86_FP ")) {
      (void)line.trim().getAsInteger(10, info.x86_fp);
    }
  }
  info.ok = info.microsoft_version != 0;
  return info;
}

const CompilerInfo &getMsvcCompilerInfo(const std::string &compiler) {
  std::lock_guard lock(compiler_mutex);
  std::vector<std::string> key{compiler, "msvc"};
  auto it = compiler_cache.find(key);
  if (it == compiler_cache.end())
    it = compiler_cache.emplace(key, queryMsvcCompiler(compiler)).first;
  return it->second;
}
#endif

// Macros that the front end defines itself (see EDG's
// util/make_predef_macro_table).
bool isFrontEndMacro(StringRef name, bool clang) {
  if (name == "_MSC_VER" || name == "_MSC_FULL_VER")
    return true;
  static const char *const names[] = {
      "__cplusplus",           "__STDC_HOSTED__",         "__STDC_VERSION__",
      "__STDC__",              "__STDC_IEC_559__",        "__STDC_IEC_559_COMPLEX__",
      "__STDC_MB_MIGHT_NEQ_WC__", "__STDC_NO_ATOMICS__",  "__STDC_NO_THREADS__",
      "__STDC_NO_VLA__",       "__STDC_UTF_16__",         "__STDC_UTF_32__",
      "__STDCPP_THREADS__",    "__STDCPP_DEFAULT_NEW_ALIGNMENT__", "__GXX_RTTI",
      "__GNUC_GNU_INLINE__",   "__GNUC_STDC_INLINE__",    "__CHAR16_TYPE__",
      "__CHAR32_TYPE__",       "__EXCEPTIONS",            "__GLIBCXX_BITSIZE_INT_N_0",
      "__GLIBCXX_TYPE_INT_N_0", "__CHAR8_TYPE__",         "__GCC_ATOMIC_CHAR8_T_LOCK_FREE"};
  for (const char *n : names)
    if (name == n)
      return true;
  if (name.starts_with("__cpp_") || name.contains('('))
    return true;
  if (clang)
    return name == "__clang__" || name.starts_with("__clang_major__") || name.starts_with("__clang_minor__") ||
           name.starts_with("__clang_patchlevel__") || name == "__clang_version__";
  return name == "__GNUC__" || name == "__GNUC_MINOR__" || name == "__GNUC_PATCHLEVEL__" || name == "__GNUG__" ||
         name == "__VERSION__";
}

// Write the compiler's predefined macros to <dir>/lib/predefined_macros.txt
// and return <dir>.
std::string writeEdgBase(StringRef macros, bool clang, const char *cross_target) {
  std::string content;
  SmallVector<StringRef, 0> lines;
  macros.split(lines, '\n');
  for (StringRef line : lines) {
    if (!line.consume_front("#define "))
      continue;
    auto [name, value] = line.split(' ');
    if (name.empty() || isFrontEndMacro(name, clang))
      continue;
    content += "gnu_or_clang no ";
    content += name;
    content += ' ';
    content += value;
    content += '\n';
  }
  SmallString<128> dir;
  if (!sys::path::cache_directory(dir))
    return "";
  sys::path::append(dir, "edgls", std::to_string(llvm::xxh3_64bits(content)));
  std::vector<StringRef> libdirs{"lib"};
#ifdef _WIN32
  std::string target_lib;
  if (cross_target)
    target_lib = std::string("lib_") + cross_target;
  libdirs.push_back(target_lib.empty() ? StringRef("lib_win32") : StringRef(target_lib));
#endif
  for (StringRef libdir : libdirs) {
    SmallString<128> lib(dir);
    sys::path::append(lib, libdir);
    if (sys::fs::create_directories(lib, true, sys::fs::perms::owner_all))
      return "";
    sys::path::append(lib, "predefined_macros.txt");
    if (sys::fs::exists(lib))
      continue;
    // Write atomically as other processes may read the file.
    int fd;
    SmallString<128> tmp;
    if (sys::fs::createUniqueFile(std::string(lib) + ".%%%%%%", fd, tmp))
      return "";
    {
      raw_fd_ostream os(fd, /*shouldClose=*/true);
      os << content;
      if (os.has_error()) {
        os.clear_error();
        sys::fs::remove(tmp);
        return "";
      }
    }
    if (sys::fs::rename(tmp, lib)) {
      sys::fs::remove(tmp);
      return "";
    }
  }
  return std::string(dir);
}

CompilerInfo queryCompiler(const std::vector<std::string> &key) {
  // key: compiler, language, flags affecting the search path
  CompilerInfo info;
  auto program = sys::findProgramByName(key[0]);
  if (!program) {
    LOG_S(WARNING) << "cannot find compiler " << key[0];
    return info;
  }
  std::vector<StringRef> argv{*program};
  for (size_t i = 2; i < key.size(); i++)
    argv.push_back(key[i]);
  argv.insert(argv.end(), {"-x", key[1], "-E", "-v", "-dM", "-"});
  // stdout has the macros and stderr has the search list.
  std::optional<std::string> macros = runAndCapture(*program, argv, false);
  std::optional<std::string> verbose = runAndCapture(*program, argv, true);
  if (!macros || !verbose) {
    LOG_S(WARNING) << "failed to query compiler " << key[0];
    return info;
  }
  int gnu[3] = {}, clang[3] = {};
  bool linux_target = false, x86_64 = false, lp64 = false, short_wchar = false;
  SmallVector<StringRef, 0> lines;
  StringRef(*macros).split(lines, '\n');
  for (StringRef line : lines) {
    if (!line.consume_front("#define "))
      continue;
    auto [name, value] = line.split(' ');
    long v = 0;
    StringRef vv = value.rtrim("L");
    if (vv.getAsInteger(10, v))
      continue;
    if (name == "__GNUC__")
      gnu[0] = (int)v;
    else if (name == "__GNUC_MINOR__")
      gnu[1] = (int)v;
    else if (name == "__GNUC_PATCHLEVEL__")
      gnu[2] = (int)v;
    else if (name == "__clang_major__")
      clang[0] = (int)v, info.clang = true;
    else if (name == "__clang_minor__")
      clang[1] = (int)v;
    else if (name == "__clang_patchlevel__")
      clang[2] = (int)v;
    else if (name == "_MSC_VER")
      info.microsoft_version = (int)v;
    else if (name == "_MSC_FULL_VER")
      info.microsoft_full_version = v;
    else if (name == "_M_IX86")
      info.target_x86 = true;
    else if (name == "_M_X64" || name == "_M_AMD64")
      info.target_x64 = true;
    else if (name == "_WIN32")
      info.target_windows = true;
    else if (name == "__linux__")
      linux_target = true;
    else if (name == "__x86_64__")
      x86_64 = true;
    else if (name == "__LP64__")
      lp64 = true;
    else if (name == "__SIZEOF_WCHAR_T__")
      short_wchar = v == 2;
    else if (name == "__aarch64__" || name == "_M_ARM64")
      info.windows_cross_target = "winarm64";
    else if (name == "__arm__" || name == "_M_ARM")
      info.windows_cross_target = "winarm32";
    else if (name == "__cplusplus")
      info.cplusplus = v;
    else if (name == "__STDC__")
      info.defines_stdc = true;
    else if (name == "__STDC_VERSION__")
      info.stdc_version = v;
  }
  info.gnu_version = gnu[0] * 10000 + gnu[1] * 100 + gnu[2];
  info.clang_version = clang[0] * 10000 + clang[1] * 100 + clang[2];
  if (linux_target && x86_64 && lp64)
    info.linux_cross_target = short_wchar ? "linux_x86_64_short_wchar" : "linux_x86_64";
  info.edg_base = writeEdgBase(*macros, info.clang, info.target_windows ? info.windows_cross_target : info.linux_cross_target);
  if (info.edg_base.empty())
    LOG_S(WARNING) << "cannot write the predefined macros of " << key[0] << "; using the default EDG base directory";

  lines.clear();
  StringRef(*verbose).split(lines, '\n');
  bool in_list = false;
  for (StringRef line : lines) {
    if (line.starts_with("#include <...> search starts here:")) {
      in_list = true;
      continue;
    }
    if (line.starts_with("End of search list."))
      break;
    if (in_list) {
      line = line.trim();
      line.consume_back(" (framework directory)");
      SmallString<256> dir(line);
      sys::path::remove_dots(dir, true);
      info.system_dirs.push_back(std::string(dir));
    }
  }
  info.ok = true;
  return info;
}

const CompilerInfo &getCompilerInfo(const std::vector<std::string> &key) {
  std::lock_guard lock(compiler_mutex);
  auto it = compiler_cache.find(key);
  if (it == compiler_cache.end()) {
    it = compiler_cache.emplace(key, queryCompiler(key)).first;
    const CompilerInfo &info = it->second;
    if (info.ok)
      LOG_S(INFO) << "compiler " << key[0] << " (" << key[1] << "): " << (info.clang ? "clang " : "gnu ")
                  << (info.clang ? info.clang_version : info.gnu_version) << ", " << info.system_dirs.size()
                  << " system include directories";
  }
  return it->second;
}

std::string absolute(const std::string &dir, StringRef path) {
  SmallString<256> ret;
#ifdef _WIN32
  if (path.size() > 1 && (path[0] == '\\' || path[0] == '/') &&
      path[1] != '\\' && path[1] != '/' && dir.size() >= 2 && dir[1] == ':') {
    ret = StringRef(dir).take_front(2);
    ret += path;
    sys::path::remove_dots(ret, true);
    return std::string(ret);
  }
#endif
  if (!sys::path::is_absolute(path))
    ret = dir;
  sys::path::append(ret, path);
  sys::path::remove_dots(ret, true);
  return std::string(ret);
}

const char *cxxStd(StringRef s) {
  s.consume_front("gnu++");
  s.consume_front("c++");
  if (s == "98" || s == "03")
    return "--c++03";
  if (s == "11" || s == "0x")
    return "--c++11";
  if (s == "14" || s == "1y")
    return "--c++14";
  if (s == "17" || s == "1z")
    return "--c++17";
  if (s == "20" || s == "2a")
    return "--c++20";
  if (s == "23" || s == "2b")
    return "--c++23";
  if (s == "26" || s == "2c")
    return "--c++26";
  return nullptr;
}

const char *cStd(StringRef s) {
  if (s == "c89" || s == "c90" || s == "gnu89" || s == "gnu90" || s == "iso9899:1990")
    return "--c89";
  if (s == "c99" || s == "c9x" || s == "gnu99" || s == "gnu9x" || s == "iso9899:1999")
    return "--c99";
  if (s == "c11" || s == "c1x" || s == "gnu11" || s == "gnu1x" || s == "iso9899:2011")
    return "--c11";
  if (s == "c17" || s == "c18" || s == "gnu17" || s == "gnu18" || s == "iso9899:2017" || s == "iso9899:2018")
    return "--c17";
  if (s == "c2x" || s == "c23" || s == "gnu2x" || s == "gnu23" || s == "c2y" || s == "gnu2y")
    return "--c23";
  return nullptr;
}

const char *cxxStdFromMacro(long v) {
  if (v >= 202400)
    return "--c++26";
  if (v >= 202302)
    return "--c++23";
  if (v >= 202002)
    return "--c++20";
  if (v >= 201703)
    return "--c++17";
  if (v >= 201402)
    return "--c++14";
  if (v >= 201103)
    return "--c++11";
  return "--c++03";
}

const char *cStdFromMacro(long v) {
  if (v >= 202311)
    return "--c23";
  if (v >= 201710)
    return "--c17";
  if (v >= 201112)
    return "--c11";
  if (v >= 199901)
    return "--c99";
  return "--c89";
}

// Options whose argument is the next command line argument and which do not
// affect the front end.
bool skipsNextArg(StringRef a) {
  static const char *const opts[] = {"-o",          "-MF",         "-MT",          "-MQ",         "-MJ",
                                     "-Xclang",     "-Xlinker",    "-Xassembler",  "-Xcuda-ptxas", "-Xarch_host",
                                     "-arch",       "-L",          "-T",           "-z",          "-u",
                                     "-e",          "--param",     "-aux-info",    "-dumpbase",   "-dumpdir",
                                     "-install_name", "-framework", "-F",          "-iprefix",    "-iwithprefix",
                                     "-iwithprefixbefore", "-ivfsoverlay", "-iframework", "-gcc-toolchain"};
  for (const char *o : opts)
    if (a == o)
      return true;
  return false;
}
} // namespace

bool buildEdgInvocation(const std::vector<const char *> &args, const std::string &main, EdgInvocation &inv) {
  if (args.empty())
    return false;
  size_t i = 0;
  // Skip compiler wrappers.
  while (i + 1 < args.size()) {
    StringRef base = sys::path::filename(args[i]);
    if (base == "ccache" || base == "sccache" || base == "distcc" || base == "icecc")
      i++;
    else
      break;
  }
  std::string compiler = args[i++];
  StringRef compiler_base = sys::path::filename(compiler);
#ifdef _WIN32
  std::string compiler_lower = compiler_base.lower();
  bool cl_driver = compiler_lower == "cl.exe" || compiler_lower == "cl" ||
                   compiler_lower == "clang-cl.exe" || compiler_lower == "clang-cl";
  bool msvc_driver = compiler_lower == "cl.exe" || compiler_lower == "cl";
  bool win32_target = StringRef(compiler).lower().find("hostx64\\x86\\") != std::string::npos ||
                      StringRef(compiler).lower().find("hostx86\\x86\\") != std::string::npos;
  if (msvc_driver && sys::path::parent_path(compiler).empty())
    if (const char *arch = getenv("VSCMD_ARG_TGT_ARCH"))
      win32_target = StringRef(arch).equals_insensitive("x86");
#else
  bool cl_driver = false, msvc_driver = false, win32_target = false;
#endif

  std::string dir;
  std::string lang_opt;
  std::vector<std::string> search_flags;
  std::vector<std::string> out, quote_includes, sys_includes, sys_after;
  const char *std_opt = nullptr;
  bool nostdinc = false, nostdincxx = false, no_warnings = false;
  bool relative_preinclude = false;
  bool native_source_charset = msvc_driver;
  int msvc_runtime = 0; // 1: static CRT, 2: DLL CRT
  bool msvc_debug_runtime = false;
  std::optional<bool> clang_permissive, clang_delayed_override;
  std::optional<bool> ms_extensions, ms_compatibility;
  std::optional<bool> rtti;
  std::string template_depth = "1024"; // Clang's default.

  auto next = [&](size_t &j) -> std::optional<std::string> {
    if (j + 1 < args.size())
      return std::string(args[++j]);
    return std::nullopt;
  };
  // First pass for -working-directory, which applies to all relative paths.
  for (size_t j = i; j < args.size(); j++) {
    StringRef a = args[j];
    if (a.consume_front("-working-directory=")) {
      dir = a.str();
    } else if (a == "-working-directory") {
      if (auto v = next(j))
        dir = *v;
    }
  }
  if (dir.empty())
    dir = sys::path::parent_path(main).str();

  auto preinclude = [&](const char *option, StringRef name) {
    relative_preinclude |= !sys::path::is_absolute(name);
    out.push_back(option);
    out.push_back(name.str());
  };

  for (size_t j = i; j < args.size(); j++) {
    StringRef a = args[j];
    if (cl_driver && (a.starts_with("/clang:") || a.starts_with("-clang:")))
      a = a.drop_front(7);
    if (a.empty() || (a[0] != '-' && !(cl_driver && a[0] == '/')))
      continue; // inputs
    auto joinedOrSep = [&](StringRef opt, std::string &val) {
      if (!a.starts_with(opt))
        return false;
      if (a.size() > opt.size()) {
        val = a.substr(opt.size()).str();
        if (val[0] == '=' && (opt == "--include-directory" || opt == "--define-macro"))
          val.erase(0, 1);
        return true;
      }
      if (auto v = next(j)) {
        val = *v;
        return true;
      }
      return false;
    };
    std::string v;
    if (cl_driver && (joinedOrSep("-imsvc", v) || joinedOrSep("/imsvc", v))) {
      sys_includes.insert(sys_includes.end(), {"--sys_include", absolute(dir, v)});
    } else if (cl_driver && (joinedOrSep("/external:I", v) || joinedOrSep("/I", v))) {
      out.insert(out.end(), {"-I", absolute(dir, v)});
    } else if (msvc_driver && (a.equals_insensitive("/utf-8") || a.equals_insensitive("-utf-8"))) {
      native_source_charset = false;
    } else if (msvc_driver && (a.starts_with_insensitive("/source-charset:") || a.starts_with_insensitive("-source-charset:"))) {
      auto charset = a.drop_front(16);
      native_source_charset = !charset.equals_insensitive("utf-8") && charset != ".65001";
    } else if (cl_driver && joinedOrSep("/D", v)) {
      out.push_back("-D" + v);
    } else if (cl_driver && joinedOrSep("/U", v)) {
      out.push_back("-U" + v);
    } else if (cl_driver && joinedOrSep("/FI", v)) {
      preinclude("--preinclude", v);
    } else if (cl_driver && (a.consume_front("/std:") || a.consume_front("-std:"))) {
      if (msvc_driver && a == "c++14") std_opt = "--ms_c++14";
      else if (msvc_driver && a == "c++17") std_opt = "--ms_c++17";
      else if (msvc_driver && a == "c++20") std_opt = "--ms_c++20";
      else if (msvc_driver && a == "c++23") std_opt = "--ms_c++23";
      else if (msvc_driver && a == "c11") std_opt = "--ms_c11";
      else if (msvc_driver && a == "c17") std_opt = "--ms_c17";
      else if (msvc_driver && a == "c23") std_opt = "--ms_c23";
      else if (a == "c++latest") std_opt = msvc_driver ? "--ms_c++latest" : "--c++26";
      else {
        std_opt = cxxStd(a);
        if (!std_opt)
          std_opt = cStd(a);
      }
      if (!msvc_driver && a != "c++latest")
        search_flags.push_back(("-std=" + a).str());
    } else if (cl_driver && (a == "/TP" || a == "-TP")) {
      lang_opt = "c++";
    } else if (cl_driver && (a == "/TC" || a == "-TC")) {
      lang_opt = "c";
    } else if (cl_driver && a == "/X") {
      nostdinc = true;
    } else if (cl_driver && (a == "/GR-" || a == "-GR-")) {
      rtti = false;
    } else if (cl_driver && (a == "/GR" || a == "-GR")) {
      rtti = true;
    } else if (cl_driver && (a == "/Zc:wchar_t-" || a == "-Zc:wchar_t-")) {
      out.push_back("--no_wchar_t_keyword");
    } else if (cl_driver && (a == "/Zc:wchar_t" || a == "-Zc:wchar_t")) {
      out.push_back("--wchar_t_keyword");
    } else if (msvc_driver && (a == "/Zc:__cplusplus" || a == "-Zc:__cplusplus")) {
      out.push_back("--ms_cplusplus_std_value");
    } else if (msvc_driver && (a == "/Zc:__cplusplus-" || a == "-Zc:__cplusplus-")) {
      out.push_back("--no_ms_cplusplus_std_value");
    } else if (msvc_driver && (a == "/permissive-" || a == "-permissive-")) {
      out.push_back("--no_ms_permissive");
    } else if (msvc_driver && (a == "/permissive" || a == "-permissive")) {
      out.push_back("--ms_permissive");
    } else if (cl_driver && !msvc_driver && (a == "/permissive-" || a == "-permissive-")) {
      out.push_back("--alternative_tokens");
      clang_permissive = false;
    } else if (cl_driver && !msvc_driver && (a == "/permissive" || a == "-permissive")) {
      out.push_back("--no_alternative_tokens");
      clang_permissive = true;
    } else if (cl_driver && !msvc_driver && a == "-fdelayed-template-parsing") {
      clang_delayed_override = true;
    } else if (cl_driver && !msvc_driver && a == "-fno-delayed-template-parsing") {
      clang_delayed_override = false;
    } else if (msvc_driver && (a == "/Zc:preprocessor" || a == "-Zc:preprocessor")) {
      out.push_back("--ms_std_preprocessor");
    } else if (msvc_driver && (a == "/Zc:preprocessor-" || a == "-Zc:preprocessor-")) {
      out.push_back("--no_ms_std_preprocessor");
    } else if (cl_driver && (a == "-MT" || a == "/MT" || a == "/MTd" || a == "-MTd" ||
                             a == "-MD" || a == "/MD" || a == "/MDd" || a == "-MDd")) {
      // These select the MSVC runtime; -MT is not GCC's dependency option.
      msvc_runtime = a.contains("MD") ? 2 : 1;
      msvc_debug_runtime = a.ends_with("d");
    } else if (a.starts_with("-working-directory")) {
      if (a == "-working-directory")
        j++;
    } else if (a == "-isystem" || a == "-idirafter" || a == "-isystem-after") {
      if (auto n = next(j)) {
        auto &to = a == "-isystem" ? sys_includes : sys_after;
        to.insert(to.end(), {"--sys_include", absolute(dir, *n)});
      }
    } else if (a.starts_with("-isystem")) {
      sys_includes.insert(sys_includes.end(), {"--sys_include", absolute(dir, a.substr(8))});
    } else if (a.starts_with("-idirafter")) {
      sys_after.insert(sys_after.end(), {"--sys_include", absolute(dir, a.substr(10))});
    } else if (joinedOrSep("-iquote", v)) {
      quote_includes.insert(quote_includes.end(), {"-I", absolute(dir, v)});
    } else if (a == "-I-") {
    } else if (joinedOrSep("--include-directory", v) || joinedOrSep("-I", v)) {
      out.insert(out.end(), {"-I", absolute(dir, v)});
    } else if (joinedOrSep("--define-macro", v) || joinedOrSep("-D", v)) {
      out.push_back("-D" + v);
    } else if (joinedOrSep("--undefine-macro", v) || joinedOrSep("-U", v)) {
      out.push_back("-U" + v);
    } else if (a == "-include" || a.starts_with("--include=")) {
      if (a == "-include") {
        if (auto n = next(j))
          preinclude("--preinclude", *n);
      } else {
        preinclude("--preinclude", a.substr(10));
      }
    } else if (a == "-imacros") {
      if (auto n = next(j))
        preinclude("--preinclude_macros", *n);
    } else if (a == "-x") {
      if (auto n = next(j))
        lang_opt = *n;
    } else if (a.starts_with("-x")) {
      lang_opt = a.substr(2).str();
    } else if (a.consume_front("-std=") || a.consume_front("--std=")) {
      std_opt = cxxStd(a);
      if (!std_opt)
        std_opt = cStd(a);
      search_flags.push_back(("-std=" + a).str());
    } else if (a == "-ansi") {
      std_opt = "ansi";
    } else if (a == "-nostdinc") {
      nostdinc = true;
      search_flags.push_back(a.str());
    } else if (a == "-nostdinc++" || a == "-nostdlibinc") {
      nostdincxx = true;
      search_flags.push_back(a.str());
    } else if (a == "-w") {
      no_warnings = true;
    } else if (a == "-fno-exceptions") {
      out.push_back("--no_exceptions");
    } else if (a == "-fms-extensions" || a == "-fno-ms-extensions") {
      ms_extensions = a == "-fms-extensions";
      search_flags.push_back(a.str());
    } else if (a == "-fms-compatibility" || a == "-fno-ms-compatibility") {
      ms_compatibility = a == "-fms-compatibility";
      search_flags.push_back(a.str());
    } else if (a.starts_with("-fms-compatibility-version=")) {
      search_flags.push_back(a.str());
    } else if (a == "-fexceptions") {
      out.push_back("--exceptions");
    } else if (a == "-fno-rtti" || a == "-frtti") {
      rtti = a == "-frtti";
    } else if (a.consume_front("-ftemplate-depth=")) {
      template_depth = a.str();
    } else if (a == "-fno-operator-names") {
      out.push_back("--no_alternative_tokens");
    } else if (a == "-foperator-names") {
      out.push_back("--alternative_tokens");
    } else if (a == "-funsigned-char") {
      out.push_back("--unsigned_chars");
    } else if (a == "-fsigned-char") {
      out.push_back("--signed_chars");
    } else if (a == "-pthread") {
      out.push_back("-D_REENTRANT");
    } else if (a == "-fopenmp") {
      out.push_back("-D_OPENMP=201511");
    } else if (a == "-target" || a == "--sysroot" || a == "-isysroot" || a == "--gcc-toolchain" ||
               a == "--gcc-install-dir") {
      search_flags.push_back(a.str());
      if (auto n = next(j)) {
        if (a == "-target" && (StringRef(*n).starts_with("i686") || StringRef(*n).starts_with("i386")))
          win32_target = true;
        search_flags.push_back(*n);
      }
    } else if (a.starts_with("--target=") || a.starts_with("--sysroot=") || a.starts_with("-isysroot") ||
               a.starts_with("-stdlib=") || a.starts_with("--gcc-toolchain=") ||
               a.starts_with("--gcc-install-dir=") || a == "-m32" || a == "-m64" || a == "-mx32" ||
               a.starts_with("-march=") || a == "-fshort-wchar" || a == "-fno-short-wchar" || a.starts_with("--config")) {
      search_flags.push_back(a.str());
      if (a == "-m32" || a.contains("i686-") || a.contains("i386-"))
        win32_target = true;
      else if (a == "-m64" || a.contains("x86_64-") || a.contains("amd64-"))
        win32_target = false;
    } else if (a == "-Xpreprocessor") {
      j++;
    } else if (skipsNextArg(a)) {
      j++;
    }
  }

  // Determine the language.
  bool cxx;
  if (lang_opt.size()) {
    StringRef l = lang_opt;
    if (l == "c" || l == "c-header" || l == "cpp-output")
      cxx = false;
    else if (l == "c++" || l == "c++-header" || l == "c++-cpp-output" || l == "cuda" || l == "objective-c++" ||
             l == "objective-c++-header")
      cxx = true;
    else
      return false;
  } else {
    auto [lang, header] = lookupExtension(main);
    if (lang == LanguageId::C)
      cxx = false;
    else if (lang == LanguageId::Cpp || lang == LanguageId::Cuda || lang == LanguageId::ObjCpp)
      cxx = true;
    else
      return false;
  }
  // The driver name (g++, g++-13, clang++) or a C++ standard imply the
  // language of headers.
  if (!cxx && lang_opt.empty() && lookupExtension(main).second &&
      (compiler_base.contains("++") || (std_opt && StringRef(std_opt).starts_with("--c++"))))
    cxx = true;
  inv.lang = cxx ? LanguageId::Cpp : LanguageId::C;

  std::string query_compiler = compiler;
#ifdef _WIN32
  if (cl_driver && !msvc_driver) {
    SmallString<256> clang_path(sys::path::parent_path(compiler));
    sys::path::append(clang_path, "clang.exe");
    query_compiler = std::string(clang_path);
  }
#endif
  std::vector<std::string> key{query_compiler, cxx ? "c++" : "c"};
  key.insert(key.end(), search_flags.begin(), search_flags.end());
  const CompilerInfo *info;
#ifdef _WIN32
  if (msvc_driver) {
    info = &getMsvcCompilerInfo(compiler);
    if (!info->ok) {
      LOG_S(ERROR) << "cannot query MSVC compiler " << compiler;
      return false;
    }
  } else
#endif
    info = &getCompilerInfo(key);
  if (!info->ok) {
    key[0] = cxx ? "c++" : "cc";
    info = &getCompilerInfo(key);
  }
#ifdef _WIN32
  if (cl_driver && info->ok) {
    if (info->target_x86)
      win32_target = true;
    else if (info->target_x64)
      win32_target = false;
    else if (!info->windows_cross_target) {
      LOG_S(ERROR) << "unsupported or undetected Windows compiler target for " << compiler;
      return false;
    }
  }
#endif

  std::vector<std::string> &res = inv.args;
  inv.windows_target = info->target_windows;
  res.clear();
  // A relative forced include is searched in the compile directory and then
  // on the include path. EDG keeps its working directory per parser thread.
  if (relative_preinclude && !dir.empty())
    res.insert(res.end(), {"--wdir", dir});
#ifdef _WIN32
  // Check instantiated function bodies as real Windows compilers do.  The
  // automatic prelinker is disabled in this build, so this does not write
  // template-instantiation files beside project sources.
  if (cxx) {
    res.push_back("--instantiate");
    res.push_back("used");
  }
#endif
  if (info->edg_base.size()) {
    res.push_back("--edg_base_dir");
    res.push_back(info->edg_base);
  }
  if (info->msvc) {
    res.push_back("--microsoft");
    // MSVC reads unmarked files in the native code page by default. EDG
    // checks for a byte order mark before applying this fallback.
    if (native_source_charset)
      res.insert(res.end(), {"--unicode_source_kind", "none"});
    if (info->microsoft_version)
      res.push_back("--microsoft_version=" + std::to_string(info->microsoft_version));
    if (info->microsoft_full_version)
      res.push_back("--microsoft_build_number=" + std::to_string(info->microsoft_full_version % 100000));
    if (info->target_x86 && info->x86_arch)
      res.push_back("-D_M_IX86=" + std::to_string(info->x86_arch));
    if (info->target_x86 && info->x86_fp)
      res.push_back("-D_M_IX86_FP=" + std::to_string(info->x86_fp));
    if (info->target_x64) {
      res.push_back("-D_M_X64=100");
      res.push_back("-D_M_AMD64=100");
    }
  } else if (info->clang) {
    // The front end picks a GNU version matching the clang version.
    res.push_back("--clang");
    res.push_back("--clang_version=" + std::to_string(info->clang_version));
    // Both clang.exe and clang-cl can target the Microsoft ABI. The compiler
    // query supplies the actual _MSC_VER, including explicit version overrides.
    if (cl_driver || (info->target_windows && info->microsoft_version) ||
        ms_compatibility.has_value()) {
      res.push_back(ms_compatibility.value_or(true) ? "--ms_compatibility" : "--no_ms_compatibility");
      if (info->microsoft_version) {
        res.push_back("--microsoft_version=" + std::to_string(info->microsoft_version));
        res.push_back("-D_MSC_VER=" + std::to_string(info->microsoft_version));
      }
      if (info->microsoft_full_version)
        res.push_back("-D_MSC_FULL_VER=" + std::to_string(info->microsoft_full_version));
    }
    if (ms_extensions.has_value())
      res.push_back(*ms_extensions ? "--ms_extensions" : "--no_ms_extensions");
    // Clang's Microsoft extensions still restrict hidden friends to ADL.
    if (cxx)
      res.push_back("--no_friend_injection");
  } else {
    res.push_back(cxx ? "--g++" : "--gcc");
    res.push_back("--gnu_version=" + std::to_string(info->gnu_version ? info->gnu_version : 140000));
  }
#ifdef _WIN32
  if (info->target_windows && info->windows_cross_target) {
    res.push_back("--target");
    res.push_back(info->windows_cross_target);
  } else if (info->linux_cross_target) {
    res.insert(res.end(), {"--target", info->linux_cross_target});
  } else if (win32_target) {
    res.push_back("--target");
    res.push_back("win32");
  }
  if (cl_driver && (msvc_runtime || msvc_driver)) {
    res.push_back("-D_MT=1");
    if (msvc_runtime == 2)
      res.push_back("-D_DLL=1");
    if (msvc_debug_runtime)
      res.push_back("-D_DEBUG=1");
  }
#endif
  if (!cxx) {
    res.push_back("--c");
    if (std_opt && StringRef(std_opt) == "ansi")
      std_opt = "--c89";
    if (!std_opt || StringRef(std_opt).starts_with("--c++"))
      std_opt = info->stdc_version ? cStdFromMacro(info->stdc_version) : "--c17";
  } else {
    if (std_opt && StringRef(std_opt) == "ansi")
      std_opt = "--c++03";
    if (!std_opt || (!StringRef(std_opt).starts_with("--c++") &&
                     !StringRef(std_opt).starts_with("--ms_c++")))
      std_opt = info->cplusplus ? cxxStdFromMacro(info->cplusplus) :
                msvc_driver ? "--ms_c++14" : "--c++17";
  }
  res.push_back(std_opt);
  if (cxx && rtti)
    res.push_back(*rtti ? "--rtti" : "--no_rtti");
  if (cxx && info->clang) {
    res.push_back("--pending_instantiations");
    res.push_back(template_depth);
  }
  if (cl_driver && info->clang && !info->defines_stdc)
    res.push_back("-U__STDC__");
  if (cl_driver && !msvc_driver && cxx) {
    StringRef standard(std_opt);
    bool delayed_by_standard = standard == "--c++03" || standard == "--c++11" ||
                               standard == "--c++14" || standard == "--c++17";
    inv.clang_delayed_templates = clang_delayed_override.value_or(
        clang_permissive.value_or(delayed_by_standard));
  } else {
    inv.clang_delayed_templates = false;
  }
  // clang-cl recognizes C++ alternative operator spellings by default, even
  // though EDG's Microsoft-compatibility mode otherwise disables them.
  if (cl_driver && !msvc_driver && cxx)
    res.push_back("--alternative_tokens");
  if (no_warnings)
    res.push_back("--no_warnings");
  if (!quote_includes.empty()) {
    res.insert(res.end(), quote_includes.begin(), quote_includes.end());
    res.push_back("--end_quote_includes");
  }
  res.insert(res.end(), out.begin(), out.end());
  // EDG searches in argument order. Clang searches every -I before -isystem,
  // including when the build command places its system flags first.
  res.insert(res.end(), sys_includes.begin(), sys_includes.end());
#ifdef _WIN32
  if (cl_driver && !nostdinc) {
    if (const char *includes = getenv("INCLUDE")) {
      SmallVector<StringRef, 16> dirs;
      StringRef(includes).split(dirs, ';', -1, false);
      for (StringRef d : dirs) {
        res.push_back("--sys_include");
        res.push_back(d.str());
      }
    } else {
      LOG_S(WARNING) << "INCLUDE is not set; start edgls from the matching MSVC developer environment";
    }
  }
#endif
  if (!nostdinc)
    for (const std::string &d : info->system_dirs) {
      if (nostdincxx && StringRef(d).contains("/c++/"))
        continue;
      res.push_back("--sys_include");
      res.push_back(d);
    }
  res.insert(res.end(), sys_after.begin(), sys_after.end());
  res.push_back(main);
  return true;
}
} // namespace ccls

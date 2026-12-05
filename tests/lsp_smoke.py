import json
import os
from pathlib import Path
import queue
import subprocess
import sys
import threading
import time
from urllib.parse import unquote

import shutil
import tempfile

_scratch = tempfile.TemporaryDirectory(prefix="edgls-test-")
root = Path(_scratch.name) / ("lsp smoke%20#" if "--special-path" in sys.argv else "lsp-smoke")
root.mkdir(exist_ok=True)
source = root / "sample.cpp"
header = root / "sample_header.h"
header.write_text("#define HEADER_VALUE 7\n", encoding="utf-8")
is_x64 = "--x64" in sys.argv
threads_arg = next((arg.split("=", 1)[1] for arg in sys.argv if arg.startswith("--threads=")), "1")
index_threads = int(threads_arg)
if index_threads < 1:
    raise ValueError("--threads must be positive")
clean = ('#include "sample_header.h"\n'
         '#include <cstdint>\n'
         '#if !defined(_MSC_VER) || !defined(_WIN32)\n#error missing compiler macros\n#endif\n'
         f'#if !defined({"_M_X64" if is_x64 else "_M_IX86"})\n#error wrong target macros\n#endif\n'
         f'static_assert(sizeof(void*) == {8 if is_x64 else 4} && sizeof(long) == 4 && sizeof(wchar_t) == 2);\n'
         'static_assert(sizeof(long double) == 8 && alignof(double) == 8);\n'
         'static_assert(HEADER_VALUE == TEST_VALUE);\n'
         'struct Aligned { alignas(16) static constexpr int value = 42; };\n'
         'struct Polymorphic { virtual ~Polymorphic() {} char padding[4]; int value; };\n'
         f'static_assert(sizeof(Polymorphic) == {16 if is_x64 else 12});\n'
         'int answer() { return HEADER_VALUE; }\n'
         'int call() { return answer(); }\n')
if "--abi" in sys.argv:
    clean += ('#include <cstddef>\n'
              'struct VirtualAligned { virtual ~VirtualAligned() {} char padding[4]; double value; };\n'
              'static_assert(offsetof(VirtualAligned, padding) == 8);\n'
              'struct VirtualAligned2 { virtual ~VirtualAligned2() {} char padding[4]; double value; };\n'
              'static_assert(offsetof(VirtualAligned2, padding) == 8);\n')
if "--dependent-constinit" in sys.argv:
    clean += ('template<int N> struct ConstinitBox { constexpr ConstinitBox() : value(N) {} int value; };\n'
              'template<int N> int constinit_template() { return [] { '
              'constinit static auto object = ConstinitBox<N>(); return object.value; }(); }\n'
              'template<int N> int direct_constinit_template() { '
              'constinit static auto object = ConstinitBox<N>(); return object.value; }\n'
              'template<int N> int scalar_constinit_template() { '
              'constinit static int value = N; return value; }\n'
              'int use_constinit_template() { return constinit_template<7>() + '
              'direct_constinit_template<7>() + scalar_constinit_template<7>(); }\n')
if "--declspec-code-seg" in sys.argv:
    clean += ('__declspec(code_seg(".sample")) void code_segment_function() {}\n'
              'struct __declspec(code_seg(".sample")) CodeSegmentClass { void f() {} };\n')
answer_line = next(i for i, line in enumerate(clean.splitlines()) if line.startswith("int answer"))
call_line = next(i for i, line in enumerate(clean.splitlines()) if line.startswith("int call"))
driver = next((arg for arg in sys.argv[1:] if not arg.startswith("--")), shutil.which("clang-cl") or "clang-cl")
if "clang" in Path(driver).name.lower():
    clean += ('constexpr int not = 1; static_assert(not == 1);\n'
              if "--clang-permissive" in sys.argv else 'static_assert(not false);\n')
    clean += ('#include <typeinfo>\n'
              'const std::type_info& static_type() { return typeid(int); }\n')
    if "--abi" in sys.argv:
        clean += ('using Callback = int (__stdcall *)(int);\n'
                  'struct Handler { static int __stdcall call(int); };\n'
                  'int Handler::call(int x) { return x; }\n'
                  'Callback member_callback = &Handler::call;\n'
                  'Callback lambda_callback = [](auto x) { return x; };\n'
                  'int (__cdecl *default_callback)(int) = +[](int x) { return x; };\n')
        if not is_x64:
            clean += 'static_assert(!__is_convertible_to(decltype(&Handler::call), decltype(default_callback)));\n'
    if "--dependent-constinit" in sys.argv:
        clean += ('struct Immediate { int value; consteval Immediate(int i) : value(i) {} };\n'
                  'template<class... Ts> int variadic_constinit(Ts...) { return [] {\n'
                  '  static constinit auto object = Immediate{2}; return object.value; }(); }\n'
                  'int use_variadic_constinit() { return variadic_constinit(1); }\n')
    if "--asio" not in sys.argv and "--requires-ctad" not in sys.argv:
        clean += ('#include <cpuid.h>\n'
                  'int cpuid_test() { unsigned a, b, c, d; return __get_cpuid(0, &a, &b, &c, &d); }\n')
if "--constexpr-division" in sys.argv:
    clean += ('constexpr double divide(double x, double y) { return x / y; }\n'
              'constexpr double divide_assign(double x, double y) { x /= y; return x; }\n'
              'static_assert(divide(4, 2) == 2 && divide_assign(4, 2) == 2);\n'
              'static_assert((false ? divide(1, 0) : 1) == 1);\n'
              'double runtime_infinity() { return 1.0 / 0.0; }\n')
if "--fold" in sys.argv:
    clean += ('template<class T> struct Traits { template<class U> static constexpr int value = sizeof(U);\n'
              '  template<class U, class V> static constexpr int sum = sizeof(U) + sizeof(V); };\n'
              'template<class T> struct FoldBox {};\n'
              'template<class T, class... Args> struct Store { using A = Traits<T>;\n'
              '  static constexpr int result = (A::template value<Args> + ...);\n'
              '  static constexpr int binary = (A::template value<Args> + ... + 10);\n'
              '  static constexpr int nested = (A::template value<FoldBox<Args>> + ...);\n'
              '  static constexpr int multi = (A::template sum<Args, int> + ...);\n'
              '  static constexpr int qualified = (Traits<FoldBox<T>>::template value<Args> + ...); };\n'
              'static_assert(Store<int, char, int>::result == 5);\n'
              'static_assert(Store<int, char, int>::binary == 15);\n'
              'static_assert(Store<int, char, int>::nested == 2);\n'
              'static_assert(Store<int, char, int>::multi == 13);\n'
              'static_assert(Store<int, char, int>::qualified == 5);\n')
    if Path(driver).name.lower() in ("cl", "cl.exe"):
        clean += ('template<class T> struct FoldBase { template<class U> static constexpr int val = sizeof(U);\n'
                  '  template<class U> using Alias = U;\n'
                  '  static constexpr int seed() { return 10; } };\n'
                  'template<class T, class... A> struct FoldDerived : FoldBase<T> {\n'
                  '  static constexpr int value = (val<A> + ...);\n'
                  '  static constexpr int seeded = (Traits<T>::template value<A> + ... + seed()); };\n'
                  'static_assert(FoldDerived<int, char, int>::value == 5);\n'
                  'static_assert(FoldDerived<int, char, int>::seeded == 15);\n')
        if "--fold-alias" in sys.argv:
            clean += ('template<class T, class... A> struct AliasFold : FoldBase<T> {\n'
                      '  static constexpr int value = (Traits<T>::template value<Alias<A>> + ...); };\n'
                      'static_assert(AliasFold<int, char, int>::value == 5);\n')
if "--permissive" in sys.argv or "--ms-extension" in sys.argv:
    clean += ('template<class T> struct LookupBase { void f() {} };\n'
              'template<class T> struct LookupDerived : LookupBase<T> { void g() { f(); } };\n'
              'void lookup_test() { LookupDerived<int> x; x.g(); }\n')
if "--rtti-override" in sys.argv:
    clean += ('#ifndef _CPPRTTI\n#error RTTI was not re-enabled\n#endif\n'
              'struct RttiBase { virtual ~RttiBase() {} };\n'
              'struct RttiDerived : RttiBase {};\n'
              'RttiDerived* rtti_test(RttiBase* p) { return dynamic_cast<RttiDerived*>(p); }\n')
if "--wchar-override" in sys.argv:
    clean += ('#include <type_traits>\n'
              'static_assert(!std::is_same_v<wchar_t, unsigned short>);\n')
if "--cplusplus-override" in sys.argv:
    clean += '#if __cplusplus != 199711L\n#error wrong __cplusplus mode\n#endif\n'
if "--preprocessor-override" in sys.argv:
    clean += '#if !defined(_MSVC_TRADITIONAL) || _MSVC_TRADITIONAL != 1\n#error wrong preprocessor mode\n#endif\n'
if "--tuple" in sys.argv:
    clean += ('#include <tuple>\n'
              'struct TupleAggregate { int first; int second; };\n'
              'struct CompleteTupleAggregate { int first; int second; };\n'
              'namespace std { template<> struct tuple_size<CompleteTupleAggregate> {}; }\n'
              'int tuple_test() { const auto [a, b] = TupleAggregate{1, 2};\n'
              '  auto [c, d] = CompleteTupleAggregate{3, 4};\n'
              '  auto [e, f] = std::tuple<int, int>{5, 6}; return a+b+c+d+e+f; }\n')
if "--qualified-expr" in sys.argv:
    clean += ('#include <type_traits>\n#include <utility>\n'
              'template<class T> struct ExprTraits { template<class U> static constexpr bool flag = true; };\n'
              'template<class T> using Enabled = std::enable_if_t<(ExprTraits<T>::template flag<T>)>;\n'
              'template<class T, class It> using EnabledIter = std::enable_if_t<\n'
              '  (ExprTraits<T>::template flag<decltype(*std::declval<It>())>)>;\n'
              'static_assert(std::is_same_v<Enabled<int>, void>);\n'
              'static_assert(std::is_same_v<EnabledIter<int, int*>, void>);\n')
    if Path(driver).name.lower() in ("cl", "cl.exe"):
        clean += ('template<class T> struct CastTraits { template<class U> using type = int; };\n'
                  'template<class T> int dependent_cast(int x) { return (CastTraits<T>::template type<T>)x; }\n'
                  'int cast_result() { return dependent_cast<int>(3); }\n')
if "--sfinae" in sys.argv:
    clean += ('#include <type_traits>\n#include <utility>\n'
              'struct QueryProbe {\n'
              '  template<class T, class P, std::enable_if_t<T::value == 1, int> = 0> int operator()(T&&, P&&) const;\n'
              '  template<class T, class P, std::enable_if_t<T::value == 2, int> = 0> int operator()(T&&, P&&) const;\n'
              '};\n'
              'constexpr QueryProbe query_probe{};\n'
              'template<class T, class P, class = void> struct CanQuery : std::false_type {};\n'
              'template<class T, class P> struct CanQuery<T, P,\n'
              '  std::void_t<decltype(query_probe(std::declval<T>(), std::declval<P>()))>> : std::true_type {};\n'
              'static_assert(!CanQuery<int, int>::value);\n')
if "--late-lookup" in sys.argv:
    clean += ('#include <type_traits>\n#include <utility>\n'
              'namespace lookup_user { struct Thing {}; struct NoQuery {}; int query(Thing); }\n'
              'namespace lookup_lib {\n'
              'template<class T, class = void> struct Trait { static constexpr bool valid = false; };\n'
              'template<class T> struct Trait<T, std::void_t<decltype(query(std::declval<T>()))>> {\n'
              '  static constexpr bool valid = true; using result = decltype(query(std::declval<T>())); };\n'
              'struct Cpo { template<class T> long operator()(T&&) const; };\n'
              'inline constexpr Cpo query{}; }\n'
              'static_assert(lookup_lib::Trait<lookup_user::Thing>::valid);\n'
              'static_assert(std::is_same_v<lookup_lib::Trait<lookup_user::Thing>::result, int>);\n'
              'static_assert(!lookup_lib::Trait<lookup_user::NoQuery>::valid);\n'
              'namespace late_adl { struct Arg {}; }\n'
              'template<class T> auto adl_call(T t) -> decltype(found_by_adl(t)) { return found_by_adl(t); }\n'
              'namespace late_adl { int found_by_adl(Arg); }\n'
              'static_assert(std::is_same_v<decltype(adl_call(late_adl::Arg{})), int>);\n')
if "--requires-ctad" in sys.argv:
    clean += ('#include <functional>\n'
              'template<class T> constexpr bool FunctionLike = requires(const T& x) { std::function(x); };\n'
              'int function_arg(int x) { return x; }\n'
              'static_assert(!FunctionLike<int>);\n'
              'static_assert(FunctionLike<decltype(&function_arg)>);\n'
              'struct FunctionWrapper { template<class T> FunctionWrapper(const T& rhs) {\n'
              '  if constexpr (requires { std::function(rhs); }) { auto f = std::function(rhs); (void)f; }\n'
              '} };\n'
              'void function_test() { FunctionWrapper a{42}; FunctionWrapper b{&function_arg}; }\n')
if "--requires-basic" in sys.argv:
    clean += ('#include <concepts>\n'
              'template<class T> concept HasMember = requires(T x) { x.member(); { x.member() } -> std::same_as<int>; };\n'
              'struct WithMember { int member(); }; struct WithoutMember {};\n'
              'static_assert(HasMember<WithMember>); static_assert(!HasMember<WithoutMember>);\n'
              'static_assert(requires(int x) { x + 1; { x + 1 } -> std::same_as<int>; });\n')
if "--requires-deferred" in sys.argv:
    clean += ('template<class T> struct Deduce { Deduce(T*); };\n'
              'template<class T> constexpr bool CanDeduce(const T& rhs) { return requires { Deduce(rhs); }; }\n'
              'static_assert(!CanDeduce(42));\n'
              'constexpr int* null_int = nullptr; static_assert(CanDeduce(null_int));\n')
if "--ms-constructor" in sys.argv:
    clean += ('struct ConstructorTest { ConstructorTest() = default;\n'
              '  ConstructorTest(const ConstructorTest&) {}\n'
              '  ConstructorTest& operator=(const ConstructorTest& rhs) {\n'
              '    if (this != &rhs) { this->ConstructorTest::~ConstructorTest();\n'
              '      this->ConstructorTest::ConstructorTest(rhs); } return *this; } };\n'
              'struct ConstructorBase { ConstructorBase() {} };\n'
              'struct ConstructorDerived : ConstructorBase {\n'
              '  void rebuild() { this->ConstructorBase::ConstructorBase(); } };\n'
              'struct TrivialConstructor {\n'
              '  void rebuild() { this->TrivialConstructor::TrivialConstructor(); } };\n')
if "--delayed-lookup" in sys.argv:
    clean += ('template<class T> int delayed_lookup(T x) { return declared_later(x); }\n'
              'int declared_later(int x) { return x; }\n'
              'int delayed_use() { return delayed_lookup(1); }\n'
              'namespace late_adl_body { struct Arg {}; int pick(Arg); }\n'
              'template<class T> int adl_first(T x) { return pick(x); }\n'
              'void* pick(int);\n'
              'int adl_first_use() { return adl_first(late_adl_body::Arg{}); }\n'
              'namespace nested_lookup { template<class T> int f(T x) { return nested_later(x); }\n'
              '  int nested_later(int x) { return x; } }\n'
              'int use_nested_lookup() { return nested_lookup::f(1); }\n'
              'template<class T> int late_object_call(T x) { return late_object(x); }\n'
              'struct LateCallable { int operator()(int x) const { return x; } };\n'
              'inline constexpr LateCallable late_object{};\n'
              'int use_late_object() { return late_object_call(1); }\n')
if "--strict-lookup" in sys.argv:
    strict_req = '' if "--strict-17" in sys.argv else 'if constexpr (requires { typename T::type; }) {} '
    clean += ('namespace strict_adl { struct Arg {}; int pick(Arg); }\n'
              'template<class T> int strict_call(T x) { ' + strict_req + 'return pick(x); }\n'
              'void* pick(strict_adl::Arg);\n'
              'int strict_use() { return strict_call(strict_adl::Arg{}); }\n')
if "--uninstantiated" in sys.argv or "--uninstantiated-requires" in sys.argv:
    requirement = 'if constexpr (requires(T x) { x.f(); }) {} ' if "--uninstantiated-requires" in sys.argv else ''
    clean += 'template<class T> constexpr int uninstantiated() { ' + requirement + 'return unavailable_in_body(); }\n'
    clean += 'template<class T> void called_template() { ' + requirement + 'unavailable_in_called_body(); }\n'
if "--asio" in sys.argv:
    clean += ('#include <boost/asio/io_context.hpp>\n#include <boost/asio/ip/tcp.hpp>\n'
              if "--asio-minimal" in sys.argv else '#include <boost/asio.hpp>\n')
    if "--asio-header-only" not in sys.argv:
        clean += 'int asio_test() { boost::asio::io_context io;\n'
        if "--asio-io-only" not in sys.argv:
            clean += '  boost::asio::ip::tcp::socket s(io);\n'
            if "--asio-socket-only" not in sys.argv:
                clean += '  boost::asio::post(s.get_executor(), []{});\n'
        clean += '  return 0; }\n'
# The compiler resolves a relative /FI through /I as well as the working directory.
forced_headers = root / "forced"
forced_headers.mkdir()
(forced_headers / "config.h").write_text("#define FORCED_VALUE 11\n", encoding="utf-8")
clean += 'static_assert(FORCED_VALUE == 11);\n'
if Path(driver).name.lower() in ("cl", "cl.exe"):
    clean += '#if defined(__EDG__) || defined(__EDG_VERSION__)\n#error wrong compiler identity\n#endif\n'
else:
    clean += ('typedef __stdcall int (*PrefixCallback)(int);\n'
              'using InnerCallback = int (__stdcall *)(int);\n'
              'static_assert(__is_same(PrefixCallback, InnerCallback));\n'
              'class Value { int x; friend class Access; };\n'
              'class Access { friend int read(Value v) { return v.x; } };\n')
source.write_text(clean, encoding="utf-8")
args = [driver, "--target=" + ("x86_64" if is_x64 else "i686") + "-pc-windows-msvc", "/std:c++17", "/GR-", "/DTEST_VALUE=7", "/I" + str(root), "/c", str(source)]
args += ["/I" + str(forced_headers), "/FIconfig.h"]
if "--permissive" in sys.argv:
    args += ["/std:c++20", "-permissive-", "/permissive"]
if "--dependent-constinit" in sys.argv:
    args += ["-std:c++20" if "clang" in Path(driver).name.lower() else "/std:c++20"]
if "--rtti-override" in sys.argv:
    args += ["-GR"]
if "--wchar-override" in sys.argv:
    args += ["/Zc:wchar_t-", "-Zc:wchar_t"]
if "--cplusplus-override" in sys.argv:
    args += ["/Zc:__cplusplus", "-Zc:__cplusplus-"]
if "--preprocessor-override" in sys.argv:
    args += ["/Zc:preprocessor", "-Zc:preprocessor-"]
if "--asio" in sys.argv:
    args += (["/std:c++20"] if Path(driver).name.lower() in ("cl", "cl.exe")
             else ["/clang:-std=c++23"])
    args += ["/DBOOST_ASIO_DISABLE_CO_AWAIT", "/DBOOST_ASIO_DISABLE_STD_ANY",
             "/DBOOST_ASIO_SEPARATE_COMPILATION", "/D_WIN32_WINNT=0x0601",
             "/I" + os.environ["BOOST_INCLUDEDIR"]]
if any(flag in sys.argv for flag in ("--requires-ctad", "--requires-basic", "--requires-deferred", "--strict-lookup", "--uninstantiated-requires")):
    args += ["/std:c++20"]
if "--strict-17" in sys.argv:
    args += ["/std:c++17"]
if "--clang-permissive" in sys.argv:
    args += ["/std:c++20", "/permissive"]
if "--clang-strict" in sys.argv:
    args += ["/permissive-"]
if "--clang-delayed" in sys.argv:
    args += ["/std:c++20", "/clang:-fdelayed-template-parsing"]
if "--clang-no-delayed" in sys.argv:
    args += ["/clang:-fno-delayed-template-parsing"]
commands = [{"directory": str(root), "file": str(source), "arguments": args}]
failed_unit = root / "failed_background.cpp"
if "--failed-unit" in sys.argv:
    failed_unit.write_text('#include "missing_fixture_header.h"\n', encoding="utf-8")
    commands.insert(0, {"directory": str(root), "file": str(failed_unit),
                        "arguments": [str(failed_unit) if arg == str(source) else arg for arg in args]})
(root / "compile_commands.json").write_text(json.dumps(commands), encoding="utf-8")
if "--generate-only" in sys.argv:
    print("Generated local smoke source and compilation database")
    sys.exit(0)
server_arg = next((arg.split('=', 1)[1] for arg in sys.argv if arg.startswith('--server=')), None)
server = (Path(server_arg).resolve() if server_arg else
          Path(__file__).resolve().parents[1] / "out/windows/edgls.exe")
wrapper = next((arg.split('=', 1)[1] for arg in sys.argv if arg.startswith('--wrapper-command=')), None)
server_command = (["cmd.exe", "/d", "/c", wrapper, "-v", "1"] if wrapper else [str(server), "-v", "1"])
cwd_arg = next((arg.split('=', 1)[1] for arg in sys.argv if arg.startswith('--server-cwd=')), None)
proc = subprocess.Popen(server_command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                        cwd=Path(cwd_arg) if cwd_arg else root)
messages = queue.Queue()
initialize_replies = []

def read_messages():
    while True:
        headers = {}
        while True:
            line = proc.stdout.readline()
            if not line:
                return
            if line in (b"\r\n", b"\n"):
                break
            key, value = line.decode("ascii").split(":", 1)
            headers[key.lower()] = value.strip()
        message = json.loads(proc.stdout.read(int(headers["content-length"])))
        if message.get("id") == 1 and "method" not in message:
            initialize_replies.append(message)
        messages.put(message)

log = []
threading.Thread(target=read_messages, daemon=True).start()


def read_log():
    if "--diagnose-shutdown" in sys.argv:
        with (root / "server-live.log").open("wb") as stream:
            for line in iter(proc.stderr.readline, b""):
                log.append(line)
                stream.write(line)
                stream.flush()
    else:
        log.extend(iter(proc.stderr.readline, b""))


threading.Thread(target=read_log, daemon=True).start()

def send(method, params=None, id=None):
    msg = {"jsonrpc": "2.0", "method": method}
    if params is not None:
        msg["params"] = params
    if id is not None:
        msg["id"] = id
    data = json.dumps(msg).encode()
    proc.stdin.write(b"Content-Length: %d\r\n\r\n" % len(data) + data)
    proc.stdin.flush()

def wait(predicate, timeout=40 if "--asio" in sys.argv or "--slow" in sys.argv else 10):
    deadline = time.monotonic() + timeout
    recent_diagnostics = []
    while time.monotonic() < deadline:
        try:
            msg = messages.get(timeout=max(0.1, deadline-time.monotonic()))
        except queue.Empty:
            break
        if msg.get("method") == "textDocument/publishDiagnostics":
            recent_diagnostics.append(msg.get("params", {}).get("diagnostics", []))
        if predicate(msg):
            return msg
    raise RuntimeError("timed out; recent diagnostics: " + json.dumps(recent_diagnostics[-3:]) +
                       "\nlog:\n" + b"".join(log).decode(errors="replace")[-5000:])

try:
    capabilities = ({"textDocument": {"publishDiagnostics": {"relatedInformation": True}}}
                    if "--related-context" in sys.argv else {})
    index_options = {"threads": index_threads}
    if "--active-priority" in sys.argv:
        index_options["interactiveThreads"] = 1
    init_options = {"index": index_options, "cache": {"directory": str(root / "cache")}}
    if "--unindexed" in sys.argv:
        index_options["blacklist"] = [r"unindexed-fixture\.cpp$"]
        init_options["request"] = {"timeout": 200}
    send("initialize", {"processId": os.getpid(), "rootUri": root.as_uri(), "capabilities": capabilities, "initializationOptions": init_options}, 1)
    wait(lambda m: m.get("id") == 1)
    send("initialized", {})
    send("textDocument/didOpen", {"textDocument": {"uri": source.as_uri(), "languageId": "cpp", "version": 1, "text": clean}})
    if "--active-priority" in sys.argv:
        send("$edg/activeDocument", {"uri": source.as_uri()})
    first = wait(lambda m: m.get("method") == "textDocument/publishDiagnostics")
    print("initial diagnostics:", json.dumps(first["params"]["diagnostics"]))
    send("textDocument/didChange", {"textDocument": {"uri": source.as_uri(), "version": 2}, "contentChanges": [{"text": clean + "int broken = missing_symbol;\n"}]})
    changed = wait(lambda m: m.get("method") == "textDocument/publishDiagnostics" and
                   any("missing_symbol" in d.get("message", "")
                       for d in m.get("params", {}).get("diagnostics", [])))
    print("changed diagnostics:", json.dumps(changed["params"]["diagnostics"]))
    send("textDocument/definition", {"textDocument": {"uri": source.as_uri()},
         "position": {"line": call_line, "character": 21}}, 3)
    definition = wait(lambda m: m.get("id") == 3).get("result") or []
    print("definition results:", len(definition) if isinstance(definition, list) else 1)
    locations = definition if isinstance(definition, list) else [definition]
    if "--special-path" in sys.argv:
        print("definition locations:", json.dumps(locations))
    definition_matches = any(
        unquote(loc.get("uri") or loc.get("targetUri", "")).lower() == unquote(source.as_uri()).lower()
        and (loc.get("range") or loc.get("targetSelectionRange", {})).get("start", {}).get("line") == answer_line
        for loc in locations
    )
    if Path(driver).name.lower() in ("cl", "cl.exe"):
        invalid = clean + ('struct BadAlignment { alignas(16) static int value; };\n'
                           'int BadAlignment::value = 42;\n')
        send("textDocument/didChange", {"textDocument": {"uri": source.as_uri(), "version": 3},
             "contentChanges": [{"text": invalid}]})
        negative = wait(lambda m: m.get("method") == "textDocument/publishDiagnostics" and
                        any(d.get("code") == 1887 for d in m.get("params", {}).get("diagnostics", [])))
        print("invalid alignment diagnostics:", len(negative["params"]["diagnostics"]))
        many_errors = clean + ''.join(f'int bad_{i} = missing_{i};\n' for i in range(120))
        send("textDocument/didChange", {"textDocument": {"uri": source.as_uri(), "version": 4},
             "contentChanges": [{"text": many_errors}]})
        many = wait(lambda m: m.get("method") == "textDocument/publishDiagnostics" and
                    len(m.get("params", {}).get("diagnostics", [])) >= 20)
        print("error-limit diagnostics:", len(many["params"]["diagnostics"]))
    if "--fold" in sys.argv and "--fold-alias" not in sys.argv:
        invalid_fold = clean + ('template<class T, class... A> struct InvalidFold {\n'
                                '  static constexpr int x = (Traits<T>::template missing<A> + ...); };\n'
                                'static_assert(InvalidFold<int, int>::x == 0);\n')
        send("textDocument/didChange", {"textDocument": {"uri": source.as_uri(), "version": 5},
             "contentChanges": [{"text": invalid_fold}]})
        missing = wait(lambda m: m.get("method") == "textDocument/publishDiagnostics" and
                       any("missing" in d.get("message", "") for d in m.get("params", {}).get("diagnostics", [])))
        print("invalid fold diagnostics:", len(missing["params"]["diagnostics"]))
        incomplete = clean + ('template<class... A> int unfinished = '
                              '(Traits<int>::template value<A> + ...;\n')
        send("textDocument/didChange", {"textDocument": {"uri": source.as_uri(), "version": 6},
             "contentChanges": [{"text": incomplete}]})
        wait(lambda m: m.get("method") == "textDocument/publishDiagnostics" and
             any(d.get("range", {}).get("start", {}).get("line", -1) >= len(clean.splitlines())
                 for d in m.get("params", {}).get("diagnostics", [])))
        send("textDocument/didChange", {"textDocument": {"uri": source.as_uri(), "version": 7},
             "contentChanges": [{"text": clean}]})
        wait(lambda m: m.get("method") == "textDocument/publishDiagnostics" and
             not m.get("params", {}).get("diagnostics"))
        print("incomplete fold recovery passed")
    if "--tuple" in sys.argv and "clang" in Path(driver).name.lower():
        invalid_tuple = clean + ('struct InvalidTuple { int a; int b; };\n'
                                 'namespace std { template<> struct tuple_size<InvalidTuple> { static int value; }; }\n'
                                 'void invalid_tuple() { auto [a, b] = InvalidTuple{}; }\n')
        send("textDocument/didChange", {"textDocument": {"uri": source.as_uri(), "version": 8},
             "contentChanges": [{"text": invalid_tuple}]})
        invalid = wait(lambda m: m.get("method") == "textDocument/publishDiagnostics" and
                       any(d.get("code") == 2839 for d in m.get("params", {}).get("diagnostics", [])))
        print("invalid tuple-size diagnostics:", len(invalid["params"]["diagnostics"]))
    if "--ms-constructor" in sys.argv:
        invalid_ctor = clean + ('void invalid_constructor(ConstructorTest* p) {\n'
                                '  p->ConstructorTest::ConstructorTest("wrong argument"); }\n'
                                'void invalid_trivial_constructor(TrivialConstructor* p) {\n'
                                '  p->TrivialConstructor::TrivialConstructor("wrong argument"); }\n')
        send("textDocument/didChange", {"textDocument": {"uri": source.as_uri(), "version": 9},
             "contentChanges": [{"text": invalid_ctor}]})
        invalid_lines = {len(clean.splitlines()) + 1, len(clean.splitlines()) + 3}
        invalid = wait(lambda m: m.get("method") == "textDocument/publishDiagnostics" and
                       invalid_lines.issubset({d.get("range", {}).get("start", {}).get("line", -1)
                                               for d in m.get("params", {}).get("diagnostics", [])}))
        print("invalid constructor diagnostics:", len(invalid["params"]["diagnostics"]))
    if "--uninstantiated" in sys.argv or "--uninstantiated-requires" in sys.argv:
        instantiated = clean + ('static_assert(uninstantiated<int>() == 0);\n'
                                'void trigger_bad_template() { called_template<int>(); }\n')
        send("textDocument/didChange", {"textDocument": {"uri": source.as_uri(), "version": 10},
             "contentChanges": [{"text": instantiated}]})
        invalid = wait(lambda m: m.get("method") == "textDocument/publishDiagnostics" and
                       all(any(name in d.get("message", "")
                               for d in m.get("params", {}).get("diagnostics", []))
                           for name in ("unavailable_in_body", "unavailable_in_called_body")))
        print("invalid instantiated-template diagnostics:", len(invalid["params"]["diagnostics"]))
    if "--uninstantiated-requires" in sys.argv:
        invalid = clean + ('template<class T> void invalid_requires(T x) {\n'
                           '  if constexpr (requires { x.f(); }) {}\n'
                           '  int bad_type = "wrong";\n'
                           '  int bad_name = missing_value;\n'
                           '}\n')
        invalid_lines = {len(clean.splitlines()) + 2, len(clean.splitlines()) + 3}
        send("textDocument/didChange", {"textDocument": {"uri": source.as_uri(), "version": 13},
             "contentChanges": [{"text": invalid}]})
        if "--clang-delayed" in sys.argv or "--clang-permissive" in sys.argv:
            wait(lambda m: m.get("method") == "textDocument/publishDiagnostics" and
                 not m.get("params", {}).get("diagnostics"))
            invalid += 'void instantiate_invalid_requires() { invalid_requires(1); }\n'
            send("textDocument/didChange", {"textDocument": {"uri": source.as_uri(), "version": 14},
                 "contentChanges": [{"text": invalid}]})
        invalid_diag = wait(lambda m: m.get("method") == "textDocument/publishDiagnostics" and
                            invalid_lines.issubset({d.get("range", {}).get("start", {}).get("line", -1)
                                                    for d in m.get("params", {}).get("diagnostics", [])}))
        print("invalid requirement-template diagnostics:", len(invalid_diag["params"]["diagnostics"]))
    if "--delayed-lookup" in sys.argv and "clang" in Path(driver).name.lower():
        invalid = clean + (
            'template<class T> constexpr int early_call(T x) { return early_later(x); }\n'
            'constexpr int early_later(int x) { return x; }\n'
            'static_assert(early_call(1) == 1);\n'
            'namespace ambiguous_adl { struct Arg {}; int choose(Arg); }\n'
            'template<class T> int ambiguous_call(T x) { return choose(x); }\n'
            'void* choose(ambiguous_adl::Arg);\n'
            'int use_ambiguous() { return ambiguous_call(ambiguous_adl::Arg{}); }\n')
        send("textDocument/didChange", {"textDocument": {"uri": source.as_uri(), "version": 11},
             "contentChanges": [{"text": invalid}]})
        invalid_diags = wait(lambda m: m.get("method") == "textDocument/publishDiagnostics" and
                             any("early_later" in d.get("message", "") for d in
                                 m.get("params", {}).get("diagnostics", [])) and
                             any(d.get("code") == 308 and "choose" in d.get("message", "")
                                 for d in m.get("params", {}).get("diagnostics", [])))
        print("invalid delayed-lookup diagnostics:", len(invalid_diags["params"]["diagnostics"]))
    if "--strict-lookup" in sys.argv:
        invalid = clean + (
            'template<class T> int strict_global(T x) { ' + strict_req + 'return strict_later(x); }\n'
            'int strict_later(int x) { return x; }\n'
            'int use_strict_global() { return strict_global(1); }\n'
            'namespace strict_nested { template<class T> int f(T x) { ' + strict_req + 'return nested_later(x); }\n'
            '  int nested_later(int x) { return x; } }\n'
            'int use_strict_nested() { return strict_nested::f(1); }\n'
            'template<class T> int strict_object_call(T x) { ' + strict_req + 'return late_object(x); }\n'
            'struct StrictCallable { int operator()(int x) const { return x; } };\n'
            'inline constexpr StrictCallable late_object{};\n'
            'int use_strict_object() { return strict_object_call(1); }\n')
        send("textDocument/didChange", {"textDocument": {"uri": source.as_uri(), "version": 12},
             "contentChanges": [{"text": invalid}]})
        invalid_diags = wait(lambda m: m.get("method") == "textDocument/publishDiagnostics" and
                             all(any(name in d.get("message", "") for d in
                                     m.get("params", {}).get("diagnostics", []))
                                 for name in ("strict_later", "nested_later", "late_object")))
        print("invalid strict-lookup diagnostics:", len(invalid_diags["params"]["diagnostics"]))
    if "--requires-deferred" in sys.argv:
        invalid = clean + ('static_assert(CanDeduce(42));\n'
                           'static_assert(!CanDeduce(null_int));\n')
        invalid_lines = {len(clean.splitlines()), len(clean.splitlines()) + 1}
        send("textDocument/didChange", {"textDocument": {"uri": source.as_uri(), "version": 15},
             "contentChanges": [{"text": invalid}]})
        negative = wait(lambda m: m.get("method") == "textDocument/publishDiagnostics" and
                        invalid_lines.issubset({d.get("range", {}).get("start", {}).get("line", -1)
                                                for d in m.get("params", {}).get("diagnostics", [])
                                                if d.get("code") == 2784}))
        print("incorrect requirement assertions:", len(negative["params"]["diagnostics"]))
    if "--sarif-controls" in sys.argv:
        invalid = ('int first_error = missing_early;\n' + clean +
                   'static_assert(false, "first\\nsecond\\tthird\\\"quoted\\r\\001");\n')
        send("textDocument/didChange", {"textDocument": {"uri": source.as_uri(), "version": 16},
             "contentChanges": [{"text": invalid}]})
        escaped = wait(lambda m: m.get("method") == "textDocument/publishDiagnostics" and
                       any('first\nsecond\tthird"quoted' in d.get("message", "")
                           for d in m.get("params", {}).get("diagnostics", [])) and
                       any('missing_early' in d.get("message", "")
                           for d in m.get("params", {}).get("diagnostics", [])) and
                       ("--abi" not in sys.argv or Path(driver).name.lower() in ("cl", "cl.exe") or
                        sum(d.get("code") == 1427 for d in m.get("params", {}).get("diagnostics", [])) == 2))
        print("escaped diagnostic messages:", len(escaped["params"]["diagnostics"]))
    if "--instantiation-context" in sys.argv:
        invalid = clean + ('template<class T> void context_template() { '
                           'static_assert(sizeof(T) == 1); }\n'
                           'template<class T> void middle_context() { context_template<T>(); }\n'
                           'void trigger_context() { middle_context<int>(); }\n')
        send("textDocument/didChange", {"textDocument": {"uri": source.as_uri(), "version": 17},
             "contentChanges": [{"text": invalid}]})
        def has_context(d):
            related = d.get("relatedInformation", [])
            text = d.get("message", "") + "\n" + "\n".join(n.get("message", "") for n in related)
            return (d.get("code") == 2784 and "instantiation" in text.lower() and
                    "context_template" in text and "middle_context" in text and
                    ("--related-context" not in sys.argv or bool(related)))
        contextual = wait(lambda m: m.get("method") == "textDocument/publishDiagnostics" and
                          any(has_context(d) for d in m.get("params", {}).get("diagnostics", [])))
        print("template-context diagnostics:", len(contextual["params"]["diagnostics"]))
    if "--dependent-constinit" in sys.argv:
        invalid = clean + ('int runtime_constinit_value();\n'
                           'template<int N> struct DynamicInitBox { '
                           'DynamicInitBox() : value(runtime_constinit_value()) {} int value; };\n'
                           'template<int N> int invalid_constinit_template() { return [] { '
                           'constinit static auto object = DynamicInitBox<N>(); return object.value; }(); }\n'
                           'int use_invalid_constinit() { return invalid_constinit_template<7>(); }\n'
                           'int invalid_nondependent_constinit() { '
                           'constinit static auto object = DynamicInitBox<1>(); return object.value; }\n')
        invalid_line = len(clean.splitlines()) + 2
        nondependent_line = len(clean.splitlines()) + 4
        expected_lines = [invalid_line, nondependent_line]
        if "clang" in Path(driver).name.lower():
            expected_lines.append(len(invalid.splitlines()))
            invalid += ('template<class... Ts> int unused_variadic(Ts...) { '
                        'static constinit int value = runtime_constinit_value(); return value; }\n')
        send("textDocument/didChange", {"textDocument": {"uri": source.as_uri(), "version": 18},
             "contentChanges": [{"text": invalid}]})
        dynamic = wait(lambda m: m.get("method") == "textDocument/publishDiagnostics" and
                       all(any(d.get("code") in (28, 3115) and
                               d.get("range", {}).get("start", {}).get("line") == line
                               for d in m.get("params", {}).get("diagnostics", []))
                           for line in expected_lines))
        print("dynamic constinit diagnostics:", len(dynamic["params"]["diagnostics"]))
    if "--declspec-code-seg" in sys.argv:
        invalid = clean + ('__declspec(code_seg(123)) void bad_section() {}\n'
                           '__declspec(unknown_windows_attribute) void unknown_attribute() {}\n')
        invalid_line = len(clean.splitlines())
        send("textDocument/didChange", {"textDocument": {"uri": source.as_uri(), "version": 19},
             "contentChanges": [{"text": invalid}]})
        negative = wait(lambda m: m.get("method") == "textDocument/publishDiagnostics" and
                        all(any(d.get("severity") == 1 and
                                d.get("range", {}).get("start", {}).get("line") == line
                                for d in m.get("params", {}).get("diagnostics", []))
                            for line in (invalid_line, invalid_line + 1)))
        print("invalid code-segment diagnostics:", len(negative["params"]["diagnostics"]))
    if "--constexpr-division" in sys.argv:
        invalid = clean + ('constexpr double bad_literal = 1.0 / 0.0;\n'
                           'constexpr double bad_call = divide(1, -0.0);\n'
                           'constexpr double bad_assign = divide_assign(1, 0);\n')
        expected_lines = set(range(len(clean.splitlines()), len(invalid.splitlines())))
        send("textDocument/didChange", {"textDocument": {"uri": source.as_uri(), "version": 20},
                                        "contentChanges": [{"text": invalid}]})
        wait(lambda m: m.get("method") == "textDocument/publishDiagnostics" and
             expected_lines.issubset({d["range"]["start"]["line"] for d in m["params"]["diagnostics"]
                                      if d.get("severity") == 1}))
    if "--unindexed" in sys.argv:
        missing = root / 'unindexed-fixture.cpp'
        missing.write_text('int unavailable_symbol;\n', encoding='utf-8')
        document = {"uri": missing.as_uri()}
        send("textDocument/didOpen", {"textDocument": {**document, "languageId": "cpp", "version": 1,
                                                         "text": 'int unavailable_symbol;\n'}})
        position = {"line": 0, "character": 4}
        span = {"start": {"line": 0, "character": 0}, "end": {"line": 0, "character": 3}}
        requests = [
            ("textDocument/hover", {"textDocument": document, "position": position}),
            ("textDocument/definition", {"textDocument": document, "position": position}),
            ("textDocument/documentSymbol", {"textDocument": document}),
            ("textDocument/codeLens", {"textDocument": document}),
            ("textDocument/foldingRange", {"textDocument": document}),
            ("textDocument/codeAction", {"textDocument": document, "range": span, "context": {"diagnostics": []}}),
            ("textDocument/semanticTokens/full", {"textDocument": document}),
            ("textDocument/semanticTokens/range", {"textDocument": document, "range": span}),
            ("textDocument/switchSourceHeader", document),
        ]
        for request_id, (method, params) in enumerate(requests, start=100):
            send(method, params, request_id)
            result = wait(lambda m: m.get('id') == request_id)
            if 'error' in result or result.get('result', 'missing') is not None:
                raise RuntimeError('Unexpected response for unindexed ' + method + ': ' + json.dumps(result))
        deadline = time.monotonic() + .3
        while time.monotonic() < deadline:
            try:
                extra = messages.get(timeout=max(.01, deadline - time.monotonic()))
            except queue.Empty:
                break
            if extra.get('id') == request_id:
                raise RuntimeError('Duplicate response for an unindexed request')
        print('Unindexed requests returned valid empty results:', len(requests))
    send("$ccls/fileInfo", {"textDocument": {"uri": (root / "unindexed.cpp").as_uri()}}, 710)
    missing_file = wait(lambda m: m.get("id") == 710)
    if "result" not in missing_file or missing_file["result"] is not None:
        raise RuntimeError("an unindexed file must return a null fileInfo result")
    send("shutdown", None, 2)
    wait(lambda m: m.get("id") == 2)
    send("exit")
    try:
        proc.wait(timeout=20)
    except subprocess.TimeoutExpired:
        if "--diagnose-shutdown" not in sys.argv:
            raise
        print("Server still running after shutdown; PID:", proc.pid, flush=True)
        proc.wait(timeout=120)
    if proc.returncode != 0:
        raise RuntimeError(f"language server exited with code {proc.returncode}")
    if "--active-priority" in sys.argv and b'prioritize active document' not in b''.join(log):
        raise RuntimeError('server did not prioritize the active document')
    diagnostics = changed["params"]["diagnostics"]
    initial = first["params"]["diagnostics"]
    if "--abi" in sys.argv:
        # offsetof on a polymorphic type is a supported compiler extension,
        # but may legitimately produce a warning.
        diagnostics = [d for d in diagnostics if d.get("severity") == 1]
        initial = [d for d in initial if d.get("severity") == 1]
    if ("--uninstantiated-requires" in sys.argv and
            Path(driver).name.lower() in ("cl", "cl.exe") and "--permissive" not in sys.argv):
        expected_lines = {i for i, line in enumerate(clean.splitlines())
                          if "unavailable_in_body" in line or "unavailable_in_called_body" in line}
        initial_ok = (len(expected_lines) == 2 and len(initial) == 2 and
                      all(d.get("code") == 20 for d in initial) and
                      {d.get("range", {}).get("start", {}).get("line") for d in initial} == expected_lines)
    elif "--expect-msvc-lookup-failure" in sys.argv:
        expected_lines = {i for i, line in enumerate(clean.splitlines())
                          if line.startswith("static_assert(std::is_same_v<lookup_lib::Trait") or
                          line.startswith("static_assert(!lookup_lib::Trait")}
        initial_ok = (len(expected_lines) == 2 and len(initial) == 2 and
                      all(d.get("code") == 2784 for d in initial) and
                      {d.get("range", {}).get("start", {}).get("line") for d in initial} == expected_lines)
    else:
        initial_ok = not initial
    missing_count = sum("missing_symbol" in d.get("message", "") for d in diagnostics)
    failures = [line for line in log if b"failed to index " in line]
    if "--failed-unit" in sys.argv:
        if not any(failed_unit.name.encode() in line for line in failures):
            raise RuntimeError("the invalid background file was never indexed")
        failures = [line for line in failures if failed_unit.name.encode() not in line]
    if len(initialize_replies) != 1 or "result" not in initialize_replies[0]:
        raise RuntimeError("expected exactly one successful initialize reply")
    if (not initial_ok or len(diagnostics) != len(initial) + 1 or missing_count != 1 or
            not definition_matches or failures):
        raise RuntimeError("diagnostics did not match expectations")
    print("LSP smoke test passed")
finally:
    if proc.poll() is None:
        proc.kill()
    (root / "server.log").write_bytes(b"".join(log))

# ==============================================================================
# Junk Calculator 2 - Ultimate CMake Build Script
# Version: 2.6.5.0
# ==============================================================================
cmake_minimum_required(VERSION 3.17)

# ★ Enable CMake 3.15+ MSVC clean runtime control policy
cmake_policy(SET CMP0091 NEW)

# ★ Elegantly force static linking (MT/MTd) across all configs.
# This permanently eliminates the "missing VCRUNTIME140.dll" error on target machines!
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

project(JunkCalculator2 VERSION 2.6.5.0 LANGUAGES CXX)

# Enforce C++ 20 Standard
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# ==============================================================================
# ==============================================================================
# 文档数据外部化：documentation.json 由运行时从 bin/data/ 读取，不再嵌入 exe
# （复制逻辑在 add_executable 之后）
# ==============================================================================

# ==============================================================================
# Core Sources & Headers Collection
# ==============================================================================
set(JC2_HEADERS
    "src/frontend/Token.h" "src/frontend/Lexer.h" "src/frontend/Expr.h" "src/frontend/Parser.h" "src/frontend/Highlight.h" "src/frontend/ASTConverter.h"
    "src/utils/fmt/Formatter.h"
    "src/utils/json/Json.h"
    "src/utils/deflate/Deflate.h"
    "src/utils/lsp/LspProtocol.h" "src/utils/lsp/LspServer.h" "src/utils/lsp/Workspace.h" "src/utils/lsp/BuiltinIndex.h" "src/utils/lsp/NameResolver.h" "src/utils/lsp/TypeChecker.h" "src/utils/lsp/Type.h" "src/utils/lsp/TypeInferrer.h"
    "src/jit/backend/ExecutableMemory.h" "src/jit/backend/Registers.h" "src/jit/backend/Operand.h" "src/jit/backend/MacroAssembler.h" "src/jit/ir/HIR.h" "src/jit/ir/HIRBuilder.h" "src/jit/frontend/BytecodeCFG.h" "src/jit/frontend/BytecodeToHIR.h" "src/jit/ir/LIR.h" "src/jit/ir/LIRBuilder.h" "src/jit/pass/GCM.h" "src/jit/pass/InstructionSelector.h" "src/jit/pass/LivenessAnalysis.h" "src/jit/pass/LinearScan.h" "src/jit/pass/ConstantFolding.h" "src/jit/pass/DCE.h" "src/jit/pass/GVN.h" "src/jit/pass/CSE.h" "src/jit/pass/AlgebraicSimplification.h" "src/jit/backend/CodeEmitter.h" "src/jit/runtime/Deoptimization.h"
    "src/memory/Value.h" "src/memory/MatrixBuild.h" "src/memory/GcHeap.h" "src/memory/SipHash.h"
    "src/math/Complex.h" "src/math/Matrix.h" "src/math/BigInt.h" "src/math/Fraction.h" "src/math/Base.h" "src/math/Tolerance.h"
    "src/lib/image/Image.h" "src/lib/decimal/Decimal.h"
    "src/vm/HelpRouter.h" "src/vm/Bytecode.h" "src/vm/BytecodeSerializer.h" "src/vm/BuiltinRegistry.h" "src/vm/PredefinedClasses.h" "src/vm/EngineInterrupt.h" "src/vm/VM.h" "src/vm/VmException.h" "src/vm/runtime/Profiler.h"
    "src/vm/internal/DunderNames.h" "src/vm/internal/JitRuntime.h" "src/vm/internal/VmInternal.h" "src/vm/internal/ClassTrait.h" "src/vm/internal/PathUtils.h" "src/vm/internal/PackageHelpers.h" "src/vm/internal/VmIndexSet.h" "src/vm/internal/JitCalloutMacros.h" "src/vm/internal/BuiltinPrelude.h" "src/vm/internal/IndexGetHelpers.h" "src/vm/classes/PredefinedClassesInternal.h" "src/vm/ops/KeyLookup.h"
    "src/cas/Symbolic.h" "src/cas/Integration.h" "src/cas/Factorization.h" "src/cas/Groebner.h" "src/cas/SymMatrix.h" "src/cas/SymIRCodegen.h"
    "src/compiler/Resolver.h" "src/compiler/IR.h" "src/compiler/IRBuilder.h" "src/compiler/IROptimizer.h" "src/compiler/RegisterAllocator.h" "src/compiler/Emitter.h"
    "src/lib/ExtensionBridge.h"
    "src/lib/jc2_extension_api.h"
    "src/lib/jc2_extension_cpp.h"
)

set(JC2_SOURCES
    "src/memory/Exceptions.cpp"
    "src/lib/ExtensionBridge.cpp"
    "src/jit/backend/ExecutableMemory.cpp"
    "src/jit/backend/MacroAssembler.cpp"
    "src/frontend/Lexer.cpp" "src/frontend/Parser.cpp" "src/frontend/ASTConverter.cpp"
    "src/utils/fmt/Formatter.cpp"
    "src/utils/json/Json.cpp"
    "src/utils/deflate/Deflate.cpp"
    "src/utils/lsp/LspProtocol.cpp" "src/utils/lsp/LspServer.cpp" "src/utils/lsp/Workspace.cpp" "src/utils/lsp/BuiltinIndex.cpp" "src/utils/lsp/NameResolver.cpp" "src/utils/lsp/TypeChecker.cpp" "src/utils/lsp/TypeInferrer.cpp"
    "src/compiler/Resolver.cpp"
    "src/compiler/IRBuilder.cpp"
    "src/compiler/IROptimizer.cpp"
    "src/compiler/RegisterAllocator.cpp"
    "src/compiler/Emitter.cpp"
    "src/vm/VM.cpp"
    "src/vm/serde/BytecodeSerializer.cpp"
    "src/vm/ops/KeyLookup.cpp" "src/vm/ops/Protocol.cpp" "src/vm/ops/IterCollect.cpp" "src/vm/ops/Apply.cpp" "src/vm/ops/Containers.cpp" "src/vm/ops/Sequences.cpp" "src/vm/ops/Orders.cpp" "src/vm/ops/Callbacks.cpp"
    "src/vm/runtime/Lifecycle.cpp" "src/vm/runtime/Registry.cpp" "src/vm/runtime/Upvalue.cpp" "src/vm/runtime/Types.cpp" "src/vm/runtime/Call.cpp" "src/vm/runtime/Invoke.cpp" "src/vm/runtime/Task.cpp" "src/vm/runtime/Exceptions.cpp" "src/vm/runtime/Import.cpp" "src/vm/runtime/Dunder.cpp" "src/vm/runtime/Profiler.cpp" "src/vm/runtime/JitHooks.cpp" "src/vm/runtime/Run.cpp" "src/vm/runtime/JitRuntime.cpp" "src/vm/runtime/JitArith.cpp" "src/vm/runtime/JitClass.cpp"
    "src/vm/builtins/Registry.cpp" "src/vm/builtins/Math.cpp" "src/vm/builtins/Matrix.cpp" "src/vm/builtins/Numbers.cpp" "src/vm/builtins/System.cpp" "src/vm/builtins/Strings.cpp" "src/vm/builtins/Arrays.cpp" "src/vm/builtins/Dict.cpp" "src/vm/builtins/Meta.cpp" "src/vm/builtins/HigherOrder.cpp" "src/vm/builtins/Calculus.cpp" "src/vm/builtins/Errors.cpp" "src/vm/builtins/Shell.cpp" "src/vm/builtins/TypeChecks.cpp" "src/vm/builtins/Sets.cpp" "src/vm/classes/PredefinedClasses.cpp" "src/vm/classes/Range.cpp" "src/vm/classes/Ast.cpp" "src/vm/classes/Exception.cpp" "src/vm/classes/BaseNum.cpp" "src/main.cpp"
    "src/cas/Symbolic.cpp" "src/cas/Integration.cpp" "src/cas/Factorization.cpp" "src/cas/Groebner.cpp" "src/cas/SymMatrix.cpp" "src/cas/SymIRCodegen.cpp"
    "src/resource.rc"
)

add_executable(JunkCalculator2 ${JC2_HEADERS} ${JC2_SOURCES})
set_target_properties(JunkCalculator2 PROPERTIES OUTPUT_NAME "jc2")
target_include_directories(JunkCalculator2 PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)

# ★ 文档数据外部化：构建后复制 documentation.json 到 bin/data/
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/data/documentation.json")
    add_custom_command(TARGET JunkCalculator2 POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:JunkCalculator2>/data"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/data/documentation.json"
            "$<TARGET_FILE_DIR:JunkCalculator2>/data/documentation.json"
        COMMENT "Copying documentation.json to bin/data/")
endif()

# ★ Build Image Module as a standalone DLL
add_library(image SHARED "src/lib/image/image_module.cpp")
target_include_directories(image PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
set_target_properties(image PROPERTIES PREFIX "") # Output image.dll instead of libimage.dll

# ★ Build Tensor Module as a standalone DLL
add_library(tensor SHARED "src/lib/tensor/tensor_module.cpp")
target_include_directories(tensor PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
set_target_properties(tensor PROPERTIES PREFIX "") # Output tensor.dll instead of libtensor.dll

# ★ Build Prob Module as a standalone DLL
add_library(prob SHARED "src/lib/prob/prob_module.cpp")
target_include_directories(prob PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
set_target_properties(prob PROPERTIES PREFIX "") # Output prob.dll instead of libprob.dll

# ★ Build Bytes Module as a standalone DLL
add_library(bytes SHARED "src/lib/bytes/bytes_module.cpp")
target_include_directories(bytes PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
set_target_properties(bytes PROPERTIES PREFIX "") # Output bytes.dll instead of libbytes.dll

# ★ Build IO Module as a standalone DLL
add_library(io SHARED "src/lib/io/io_module.cpp")
target_include_directories(io PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
set_target_properties(io PROPERTIES PREFIX "") # Output io.dll instead of libio.dll

# ★ Build FFI Module as a standalone DLL
add_library(ffi SHARED "src/lib/ffi/ffi_module.cpp")
target_include_directories(ffi PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
set_target_properties(ffi PROPERTIES PREFIX "") # Output ffi.dll instead of libffi.dll

# ★ Build Socket Module as a standalone DLL
add_library(socket SHARED "src/lib/socket/socket_module.cpp")
target_include_directories(socket PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
set_target_properties(socket PROPERTIES PREFIX "") # Output socket.dll instead of libsocket.dll

# ★ Build JSON Module as a standalone DLL
add_library(json SHARED "src/lib/json/json_module.cpp")
target_include_directories(json PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
set_target_properties(json PROPERTIES PREFIX "") # Output json.dll instead of libjson.dll

# ★ Build Latex Module as a standalone DLL
add_library(latex SHARED "src/lib/latex/latex_module.cpp")
target_include_directories(latex PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
set_target_properties(latex PROPERTIES PREFIX "") # Output latex.dll instead of liblatex.dll

# ★ Build Window Module as a standalone DLL
add_library(window SHARED "src/lib/window/window_module.cpp")
target_include_directories(window PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
set_target_properties(window PROPERTIES PREFIX "") # Output window.dll instead of libwindow.dll

# ★ Build Decimal Module as a standalone DLL
add_library(decimal SHARED "src/lib/decimal/decimal_module.cpp")
target_include_directories(decimal PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
set_target_properties(decimal PROPERTIES PREFIX "") # Output decimal.dll instead of libdecimal.dll

# ★ Build Regex Module as a standalone DLL
add_library(regex SHARED "src/lib/regex/regex_module.cpp")
target_include_directories(regex PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
set_target_properties(regex PROPERTIES PREFIX "") # Output regex.dll instead of libregex.dll

# ★ Cryptography primitives (static lib: P0 层，crypto 模块与后续 tls 模块共用)
set(JC2_CRYPTO_SOURCES
    "src/lib/internal/crypto/hash/Sha256.cpp"
    "src/lib/internal/crypto/hash/Sha512.cpp"
    "src/lib/internal/crypto/pubkey/Curve.cpp"
    "src/lib/internal/crypto/hash/Hmac.cpp"
    "src/lib/internal/crypto/hash/Hkdf.cpp"
    "src/lib/internal/crypto/cipher/AesGcm.cpp"
    "src/lib/internal/crypto/pubkey/X25519.cpp"
    "src/lib/internal/crypto/pubkey/BigNum.cpp"
    "src/lib/internal/crypto/pki/Der.cpp"
    "src/lib/internal/crypto/pubkey/P256.cpp"
    "src/lib/internal/crypto/pubkey/Rsa.cpp"
    "src/lib/internal/crypto/pki/Hostname.cpp"
    "src/lib/internal/crypto/pki/X509.cpp"
    "src/lib/internal/crypto/util/Random.cpp"
    "src/lib/internal/crypto/pki/TrustStore.cpp"
)
add_library(jc2_crypto STATIC ${JC2_CRYPTO_SOURCES})
target_include_directories(jc2_crypto PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
if(WIN32)
    # bcrypt: BCryptGenRandom；crypt32: 枚举系统 ROOT 证书存储
    target_link_libraries(jc2_crypto PUBLIC bcrypt crypt32)
endif()
if(MSVC)
    target_compile_options(jc2_crypto PRIVATE /W4 /WX /utf-8 /bigobj /EHsc)
endif()

# 注意：src/lib/internal/ 是引擎内部支撑代码（密码学/网络栈），**不是**原生模块，
# 不进下面的 foreach(mod IN ITEMS ...) 列表，只编进 jc2_crypto / jc2_tls 静态库。
# ★ Codec primitives (static lib: P0 层，inflate 模块与后续压缩容器共用)
# 裸 DEFLATE 复用 src/utils/deflate/Deflate.cpp（不重写解压器），
# 这一层只做 gzip/zlib 容器外壳 + 校验和。
set(JC2_CODEC_SOURCES
    "src/lib/internal/codec/Gzip.cpp"
    "src/lib/internal/codec/Hex.cpp"
    "src/utils/deflate/Deflate.cpp"
)
add_library(jc2_codec STATIC ${JC2_CODEC_SOURCES})
target_include_directories(jc2_codec PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
if(MSVC)
    target_compile_options(jc2_codec PRIVATE /W4 /WX /utf-8 /bigobj /EHsc)
endif()

# ★ TLS 1.3 client（静态库：tls 模块与后续 http 接线共用）
add_library(jc2_tls STATIC "src/lib/internal/net/tls/TlsClient.cpp" "src/lib/internal/net/TcpStream.cpp")
target_include_directories(jc2_tls PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(jc2_tls PUBLIC jc2_crypto)
if(WIN32)
    target_link_libraries(jc2_tls PUBLIC ws2_32)
endif()
if(MSVC)
    target_compile_options(jc2_tls PRIVATE /W4 /WX /utf-8 /bigobj /EHsc)
endif()

# ★ Build TLS Module as a standalone DLL
add_library(tls SHARED "src/lib/tls/tls_module.cpp")
target_include_directories(tls PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(tls PRIVATE jc2_tls)
set_target_properties(tls PROPERTIES PREFIX "") # Output tls.dll instead of libtls.dll
# ★ Build Crypto Module as a standalone DLL（把原语暴露给脚本，供向量测试）
add_library(crypto SHARED "src/lib/crypto/crypto_module.cpp")
target_include_directories(crypto PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(crypto PRIVATE jc2_crypto)
set_target_properties(crypto PROPERTIES PREFIX "") # Output crypto.dll instead of libcrypto.dll

# ★ Build Inflate Module as a standalone DLL（gzip/zlib/raw DEFLATE 解压）
add_library(inflate SHARED "src/lib/inflate/inflate_module.cpp")
target_include_directories(inflate PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(inflate PRIVATE jc2_codec)
set_target_properties(inflate PROPERTIES PREFIX "") # Output inflate.dll instead of libinflate.dll

# ★ Build Deflate Module as a standalone DLL（gzip/zlib/raw DEFLATE 压缩）
add_library(deflate SHARED "src/lib/deflate/deflate_module.cpp")
target_include_directories(deflate PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(deflate PRIVATE jc2_codec)
set_target_properties(deflate PROPERTIES PREFIX "") # Output deflate.dll instead of libdeflate.dll

# ★ Symbol collector: 离线收集每个 dll 模块符号 → sidecar json（不 LoadLibrary）
function(add_symbol_collector mod)
    add_executable(collect_${mod} "src/lib/collect_main.cpp" "src/lib/collect_api.cpp")
    target_include_directories(collect_${mod} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_definitions(collect_${mod} PRIVATE "JC2_MODULE_SOURCE=\"${mod}/${mod}_module.cpp\"")
    if(MSVC)
        target_compile_options(collect_${mod} PRIVATE /utf-8 /EHsc)
    endif()
    if(WIN32)
        target_link_libraries(collect_${mod} PRIVATE ws2_32 User32 Gdi32 imm32)
    endif()
    # 收集器是构建时工具，产物放到 collector/ 子目录，不污染主输出目录
    set_target_properties(collect_${mod} PROPERTIES
        EXCLUDE_FROM_ALL TRUE
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/collector"
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/collector"
        ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/collector")
    add_custom_command(TARGET ${mod} POST_BUILD
        COMMAND $<TARGET_FILE:collect_${mod}> "${mod}" "$<TARGET_FILE_DIR:${mod}>/${mod}.json"
        DEPENDS collect_${mod}
        COMMENT "Collecting symbols: ${mod}.json")
endfunction()

foreach(mod IN ITEMS image tensor prob bytes io ffi socket json latex window decimal regex crypto tls inflate deflate)
    add_symbol_collector(${mod})
endforeach()

# 符号收集器直接 include 模块源码，因此也要能链接到原语静态库
target_link_libraries(collect_crypto PRIVATE jc2_crypto)
target_link_libraries(collect_tls PRIVATE jc2_tls)
target_link_libraries(collect_inflate PRIVATE jc2_codec)
target_link_libraries(collect_deflate PRIVATE jc2_codec)

# ★ Critical Linkage for Win32 OS:
# ws2_32 (Networking), User32 & Gdi32 (Native GUI), imm32 (IME Focus Control)
if(WIN32)
    target_link_libraries(JunkCalculator2 PRIVATE ws2_32 User32 Gdi32 imm32)
    target_link_libraries(socket PRIVATE ws2_32)
    target_link_libraries(window PRIVATE User32 Gdi32 imm32)
endif()

# ★ Output libraries directly to the lib/ directory
set(JC2_LIBS image tensor prob bytes ffi socket json latex window decimal regex io crypto tls inflate deflate)
foreach(mod ${JC2_LIBS})
    set_target_properties(${mod} PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/lib"
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/lib"
        ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/lib"
    )
endforeach()

# ==============================================================================
# Extreme Compiler Optimization & Safety Levels
# ==============================================================================
if(MSVC)
    # /utf-8: Prevent encoding corruption | /EHsc: Standard C++ exception handling
    foreach(target JunkCalculator2 ${JC2_LIBS})
        target_compile_options(${target} PRIVATE /W4 /WX /utf-8 /bigobj /EHsc)
    endforeach()

    # Extreme Release mode optimization (Enabled LTCG for maximum performance)
    set(CMAKE_CXX_FLAGS_RELEASE "${CMAKE_CXX_FLAGS_RELEASE} /O2 /Oi /Ot /arch:AVX2 /Gw /Gy /Zc:inline /GL")
    set(CMAKE_EXE_LINKER_FLAGS_RELEASE "${CMAKE_EXE_LINKER_FLAGS_RELEASE} /OPT:REF /OPT:ICF /LTCG")
    set(CMAKE_SHARED_LINKER_FLAGS_RELEASE "${CMAKE_SHARED_LINKER_FLAGS_RELEASE} /OPT:REF /OPT:ICF /LTCG")
else()
    foreach(target JunkCalculator2 ${JC2_LIBS})
        target_compile_options(${target} PRIVATE -Wall -Wextra -Werror -O3 -march=native)
        # Force static linking for MinGW to ensure portability (Green version)
        if(MINGW OR CYGWIN)
            target_link_options(${target} PRIVATE -static -static-libgcc -static-libstdc++)
        endif()
    endforeach()

    # Enable Link Time Optimization (LTO) for GCC/Clang
    include(CheckIPOSupported)
    check_ipo_supported(RESULT ipo_supported)
    if(ipo_supported)
        set_target_properties(JunkCalculator2 ${JC2_LIBS} PROPERTIES INTERPROCEDURAL_OPTIMIZATION TRUE)
    endif()
endif()

# ==============================================================================
# Post-Build Resource Injection (Auto-Copying directories)
# ==============================================================================
# ★ Use a custom target (ALL) to ensure directories are synced on EVERY build,
# even if the C++ executable itself didn't need to be recompiled.
# Using COMMAND directly inside add_custom_target guarantees execution across all generators.
set(SYNC_CMD_DATA "")
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/data")
    set(SYNC_CMD_DATA COMMAND ${CMAKE_COMMAND} -E copy_directory "${CMAKE_CURRENT_SOURCE_DIR}/data" "$<TARGET_FILE_DIR:JunkCalculator2>/data")
endif()

set(SYNC_CMD_MODULES "")
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/modules")
    set(SYNC_CMD_MODULES COMMAND ${CMAKE_COMMAND} -E copy_directory "${CMAKE_CURRENT_SOURCE_DIR}/modules" "$<TARGET_FILE_DIR:JunkCalculator2>/modules")
endif()

set(SYNC_CMD_EXAMPLES "")
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/examples")
    set(SYNC_CMD_EXAMPLES COMMAND ${CMAKE_COMMAND} -E copy_directory "${CMAKE_CURRENT_SOURCE_DIR}/examples" "$<TARGET_FILE_DIR:JunkCalculator2>/examples")
endif()

set(SYNC_CMD_TESTS "")
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/tests")
    # ★ 先删再拷：copy_directory 只增不删，源码里删除或改名过的测试会残留在
    #   构建产物里，被 `jc2 test` 当成正式测试跑（曾实测到 19 个这样的幽灵测试）。
    set(SYNC_CMD_TESTS
        COMMAND ${CMAKE_COMMAND} -E rm -rf "$<TARGET_FILE_DIR:JunkCalculator2>/test/tests"
        COMMAND ${CMAKE_COMMAND} -E copy_directory "${CMAKE_CURRENT_SOURCE_DIR}/test/tests" "$<TARGET_FILE_DIR:JunkCalculator2>/test/tests")
endif()

# http_tests (vector/network tests + their fixtures) is synced to the build tree for
# local development only; it is NOT part of the release package. Users download
# JunkCalculator2-<ver>-http_tests.zip on demand and unpack it at the package root.
set(SYNC_CMD_HTTP_TESTS "")
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/http_tests")
    # ★ 同上：先删再拷，避免陈旧夹具/测试残留
    set(SYNC_CMD_HTTP_TESTS
        COMMAND ${CMAKE_COMMAND} -E rm -rf "$<TARGET_FILE_DIR:JunkCalculator2>/test/http_tests"
        COMMAND ${CMAKE_COMMAND} -E copy_directory "${CMAKE_CURRENT_SOURCE_DIR}/test/http_tests" "$<TARGET_FILE_DIR:JunkCalculator2>/test/http_tests")
endif()

# jit_tests 也只同步到构建产物供本地开发用，同样不打包（见下方 install 段的说明）。
# 不同步的话，`jc2 --jit test test/jit_tests` 在安装后的产物里找不到该目录。
set(SYNC_CMD_JIT_TESTS "")
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/jit_tests")
    set(SYNC_CMD_JIT_TESTS
        COMMAND ${CMAKE_COMMAND} -E rm -rf "$<TARGET_FILE_DIR:JunkCalculator2>/test/jit_tests"
        COMMAND ${CMAKE_COMMAND} -E copy_directory "${CMAKE_CURRENT_SOURCE_DIR}/test/jit_tests" "$<TARGET_FILE_DIR:JunkCalculator2>/test/jit_tests")
endif()

add_custom_target(SyncResources ALL
    ${SYNC_CMD_DATA}
    ${SYNC_CMD_MODULES}
    ${SYNC_CMD_EXAMPLES}
    ${SYNC_CMD_TESTS}
    ${SYNC_CMD_HTTP_TESTS}
    ${SYNC_CMD_JIT_TESTS}
    COMMENT "Syncing resource directories (data, modules, examples, test/tests, test/http_tests, test/jit_tests) to build output..."
)
add_dependencies(SyncResources JunkCalculator2)

# ==============================================================================
# CPack Installation & Release Packaging Rules
# ==============================================================================
install(TARGETS JunkCalculator2 RUNTIME DESTINATION bin)
install(TARGETS ${JC2_LIBS}
    RUNTIME DESTINATION bin/lib
    LIBRARY DESTINATION bin/lib
)

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/data")
    install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/data" DESTINATION bin PATTERN "Prime.bin" EXCLUDE)
endif()
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/modules")
    install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/modules" DESTINATION bin)
endif()
# ★ Make sure examples are included in the released ZIP!
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/examples")
    install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/examples" DESTINATION bin)
endif()
# Make sure the always-on tests are included in the released ZIP.
# test/http_tests and test/jit_tests are NOT packaged: the former is an on-demand
# download, the latter is JIT-specific.
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test/tests")
    install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/test/tests" DESTINATION bin/test/tests)
endif()

# Optional http_tests attachment (tests + vector fixtures) for on-demand download:
#   cmake --build <build-dir> --target http_tests_package
add_custom_target(http_tests_package
    COMMAND ${CMAKE_COMMAND} -E tar cf "${CMAKE_BINARY_DIR}/JunkCalculator2-${PROJECT_VERSION}-http_tests.zip" --format=zip test/http_tests
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    COMMENT "Packaging the optional http_tests bundle")


if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/README.md")
    install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/README.md" DESTINATION .)
endif()
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE.txt")
    install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE.txt" DESTINATION .)
endif()

set(CPACK_GENERATOR "ZIP")
set(CPACK_PACKAGE_NAME "JunkCalculator2")
set(CPACK_PACKAGE_VERSION "2.6.5.0")
set(CPACK_PACKAGE_VENDOR "Yu Liangyang")
set(CPACK_PACKAGE_FILE_NAME "${CPACK_PACKAGE_NAME}-${CPACK_PACKAGE_VERSION}-Windows-x64")
include(CPack)

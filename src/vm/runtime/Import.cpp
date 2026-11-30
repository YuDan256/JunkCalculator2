#include "vm/VM.h"
#include "vm/HelpRouter.h"
#include "vm/BytecodeSerializer.h"
#include "vm/internal/DunderNames.h"
#include "vm/internal/VmInternal.h"
#include "vm/internal/PathUtils.h"
#include "vm/internal/PackageHelpers.h"
#include "frontend/Utf8.h"
#include "frontend/Lexer.h"
#include "frontend/Parser.h"
#include "frontend/Highlight.h"
#include "frontend/ASTConverter.h"
#include "compiler/IRBuilder.h"
#include "compiler/IROptimizer.h"
#include "compiler/RegisterAllocator.h"
#include "compiler/Emitter.h"
#include "lib/ExtensionBridge.h"
#include "memory/GcHeap.h"

extern bool g_showIR;

namespace jc {


static bool isPackageDir(const std::filesystem::path& dir) {
    std::error_code ec;
    return std::filesystem::is_directory(dir, ec) &&
           std::filesystem::is_regular_file(dir / "init.jc2", ec);
}

static std::string packagePathString(const std::filesystem::path& p) {
    auto u = p.u8string();
    return std::string(u.begin(), u.end());
}

static ObjNamespace* packageNamespace(const Value& v) {
    if (!v.isObjType(ObjType::NAMESPACE)) return nullptr;
    return static_cast<ObjNamespace*>(v.asObj());
}

static void packageAttach(ObjNamespace* parent, const std::string& name, const Value& child) {
    auto it = parent->fields.find(name);
    if (it != parent->fields.end()) {
        Value existing = *(it->second.upval->location);
        if (existing.isObjType(ObjType::NAMESPACE) && child.isObjType(ObjType::NAMESPACE) &&
            existing.asObj() == child.asObj()) {
            return;
        }
        JC2_THROW(RuntimeError, "Package member '" + name + "' already defined by init.jc2.");
    }
    parent->setField(name, child);
}

Value VM::execPackageImport(const std::string& name) {
    const std::string cacheKey = "pkg:" + name;
    auto cached = loadedModules.find(cacheKey);
    if (cached != loadedModules.end()) return cached->second;
    if (loadingPackages.count(name)) {
        JC2_THROW(RuntimeError, "Circular package import: '" + name + "'.");
    }
    std::vector<std::string> parts;
    if (name.find('/') != std::string::npos || name.find('\\') != std::string::npos) {
        parts.push_back(name);
    } else {
        size_t start = 0;
        while (true) {
            size_t dot = name.find('.', start);
            parts.push_back(name.substr(start, dot == std::string::npos ? std::string::npos : dot - start));
            if (dot == std::string::npos) break;
            start = dot + 1;
        }
    }
    if (parts.empty() || parts[0].empty()) JC2_THROW(RuntimeError, "Invalid package name.");

    std::string rootResolved = helpers::safeResolveImportPath(parts[0]);
    std::filesystem::path rootDir = to_path(rootResolved);
    if (!isPackageDir(rootDir)) {
        JC2_THROW(RuntimeError, "'" + parts[0] + "' is not a package (missing init.jc2).");
    }

    loadingPackages.insert(name);
    try {
        Value rootVal = execImport(packagePathString(rootDir / "init.jc2"));
        ObjNamespace* rootNs = packageNamespace(rootVal);
        if (!rootNs) JC2_THROW(RuntimeError, "Package init did not produce a namespace.");
        rootNs->name = parts[0];
        rootNs->is_package = true;

        ObjNamespace* parent = rootNs;
        std::filesystem::path currentDir = rootDir;
        for (size_t i = 1; i < parts.size(); ++i) {
            const std::string& seg = parts[i];
            if (seg == "init") {
                JC2_THROW(RuntimeError, "Package entry 'init' is reserved and cannot be imported as a submodule.");
            }
            std::filesystem::path base = currentDir / seg;
            std::filesystem::path src = base; src += ".jc2";
            std::filesystem::path jcb = base; jcb += ".jcb";
            std::filesystem::path dll = base; dll += ".dll";
            std::error_code ec;
            bool hasSrc = std::filesystem::is_regular_file(src, ec);
            bool hasJcb = std::filesystem::is_regular_file(jcb, ec);
            bool hasDll = std::filesystem::is_regular_file(dll, ec);
            bool hasPkg = isPackageDir(base);
            if ((hasSrc && hasDll) || (hasJcb && hasDll) ||
                (hasPkg && (hasSrc || hasJcb || hasDll))) {
                JC2_THROW(RuntimeError, "Ambiguous package submodule '" + seg + "' in '" +
                                        packagePathString(currentDir) + "'.");
            }
            Value childVal;
            std::filesystem::path nextDir = currentDir;
            auto existingIt = parent->fields.find(seg);
            if (existingIt != parent->fields.end()) {
                childVal = *(existingIt->second.upval->location);
                ObjNamespace* existingNs = packageNamespace(childVal);
                if (!existingNs) {
                    JC2_THROW(RuntimeError, "Package member '" + seg + "' already defined by init.jc2.");
                }
                if (hasPkg) nextDir = base;
            } else if (hasSrc) childVal = execImport(packagePathString(src));
            else if (hasJcb) childVal = execImport(packagePathString(jcb));
            else if (hasDll) childVal = execImport(packagePathString(dll));
            else if (hasPkg) {
                childVal = execImport(packagePathString(base / "init.jc2"));
                nextDir = base;
            } else {
                JC2_THROW(RuntimeError, "Cannot find package submodule '" + seg + "' in '" +
                                        packagePathString(currentDir) + "'.");
            }
            ObjNamespace* childNs = packageNamespace(childVal);
            if (!childNs) JC2_THROW(RuntimeError, "Package submodule '" + name + "' did not produce a namespace.");
            childNs->is_package = true;
            packageAttach(parent, seg, childVal);
            parent = childNs;
            currentDir = nextDir;
        }
        loadedModules[cacheKey] = rootVal;
        loadingPackages.erase(name);
        return rootVal;
    } catch (...) {
        loadingPackages.erase(name);
        throw;
    }
}

Value VM::execImport(std::string name, bool packagePath) {
    if (packagePath) return execPackageImport(name);
    std::string displayName = from_path(to_path(name).stem());
    {
        std::string probe = helpers::safeResolveImportPath(name);
        std::error_code ec;
        if (std::filesystem::is_directory(to_path(probe), ec)) {
            if (isPackageDir(to_path(probe))) return execPackageImport(name);
            bool pathLike = name.find('/') != std::string::npos ||
                            name.find('\\') != std::string::npos ||
                            (!name.empty() && name[0] == '.');
            if (pathLike) {
                JC2_THROW(RuntimeError, "Directory '" + name + "' is not a package (missing init.jc2).");
            }
            // 裸名字可能撞到同名目录；继续找 .jc2/.jcb/.dll。
        }
    }

    // 相对导入先规范成实际文件路径，避免不同包里的 "./inner" 共用缓存键。
    if (!packagePath) {
        auto canonicalCandidate = [](const std::string& candidate) {
            std::string p = helpers::safeResolveImportPath(candidate);
            std::error_code ec;
            if (std::filesystem::is_regular_file(to_path(p), ec)) return p;
            return std::string();
        };
        std::string canonical = canonicalCandidate(name);
        if (canonical.empty()) canonical = canonicalCandidate(name + ".jc2");
        if (canonical.empty()) canonical = canonicalCandidate(name + ".jcb");
        if (canonical.empty()) canonical = canonicalCandidate(name + ".dll");
        if (!canonical.empty()) name = canonical;
    }

    std::string baseName = displayName;

    if (loadedModules.count(name)) {
        importedModules.insert(name);
        return loadedModules[name];
    }

    ObjNamespace* ns = GcHeap::get().allocate<ObjNamespace>();
    loadedModules[name] = Value(ns);
    ns->name = displayName;

    std::string resolved = "";
    
#if defined(_WIN32)
    std::string nativeExt = ".dll";
#else
    std::string nativeExt = ".so";
#endif
    std::string nativeName = name;
    if (nativeName.length() < nativeExt.length() || nativeName.substr(nativeName.length() - nativeExt.length()) != nativeExt) {
        nativeName += nativeExt;
    }

    // 1. 优先查找 <exe_dir>/lib/ 下的原生库
#if defined(_WIN32)
    wchar_t exePath[MAX_PATH];
    if (GetModuleFileNameW(NULL, exePath, MAX_PATH)) {
        std::string modPath = from_path(std::filesystem::path(exePath).parent_path() / "lib" / to_path(nativeName));
        if (std::filesystem::is_regular_file(to_path(modPath))) resolved = modPath;
    }
#else
    char exePath[4096];
    ssize_t count = readlink("/proc/self/exe", exePath, 4096);
    if (count != -1) {
        std::string modPath = from_path(std::filesystem::path(std::string(exePath, count)).parent_path() / "lib" / to_path(nativeName));
        if (std::filesystem::is_regular_file(to_path(modPath))) resolved = modPath;
    }
#endif

    // 2. 其次查找当前目录下的原生库
    if (resolved.empty()) {
        std::string localModPath = helpers::safeResolveImportPath(nativeName);
        if (std::filesystem::is_regular_file(to_path(localModPath))) resolved = localModPath;
    }

    // 3. 优先 .jc2 源码；源码存在时忽略同名 .jcb。
    std::string jc2Path = "";
    if (resolved.empty()) {
        std::string p = helpers::safeResolveImportPath(name);
        if (from_path(to_path(p).extension()) == ".jc2" && std::filesystem::is_regular_file(to_path(p))) {
            jc2Path = p;
        } else {
            p = helpers::safeResolveImportPath(name + ".jc2");
            if (std::filesystem::is_regular_file(to_path(p))) jc2Path = p;
        }
    }

    // 4. 没有源码时才用 .jcb 字节码
    std::string jcbPath = "";
    if (resolved.empty() && jc2Path.empty()) {
        std::string p = helpers::safeResolveImportPath(name);
        if (from_path(to_path(p).extension()) == ".jcb" && std::filesystem::is_regular_file(to_path(p))) {
            jcbPath = p;
        } else {
            p = helpers::safeResolveImportPath(name + ".jcb");
            if (std::filesystem::is_regular_file(to_path(p))) jcbPath = p;
        }
    }

    if (resolved.empty() && jcbPath.empty() && jc2Path.empty()) {
        loadedModules.erase(name);
        JC2_THROW(RuntimeError, "Cannot find library or module '" + name + "'.");
    }

    importedModules.insert(name);

    std::shared_ptr<CompiledFunction> modFn;
    std::string executePath;

    if (!resolved.empty()) {
        std::string ext = from_path(to_path(resolved).extension());
#if defined(_WIN32)
        HMODULE handle = LoadLibraryW(to_path(resolved).wstring().c_str());
        if (!handle) { loadedModules.erase(name); JC2_THROW(RuntimeError, "Failed to load dynamic library '" + resolved + "'."); }
        auto init_fn = (JC2_ExtensionInitFunc)GetProcAddress(handle, "jc2_extension_init");
#else
        void* handle = dlopen(resolved.c_str(), RTLD_NOW);
        if (!handle) { loadedModules.erase(name); JC2_THROW(RuntimeError, "Failed to load dynamic library '" + resolved + "': " + dlerror()); }
        auto init_fn = (JC2_ExtensionInitFunc)dlsym(handle, "jc2_extension_init");
#endif
        if (!init_fn) {
            loadedModules.erase(name);
            JC2_THROW(RuntimeError, "Dynamic library '" + resolved + "' does not export 'jc2_extension_init'.");
        }

        std::unordered_map<std::string, Value> tempGlobals;
        std::unordered_map<std::string, NativeCallable> tempNatives;
        std::unordered_map<std::string, std::set<int>> tempArity;
        std::unordered_map<std::string, std::vector<std::string>> tempParamNames;
        std::unordered_map<std::string, std::string> tempRestName;
        std::unordered_map<std::string, std::vector<std::string>> tempKwargNames;
        std::unordered_map<std::string, std::string> tempKwargsName;
        std::unordered_map<std::string, int> tempKwargDefaultCount;

        ModuleLoadContext mctx = { &tempGlobals, &tempNatives, &tempArity, &tempParamNames, &tempRestName, &tempKwargNames, &tempKwargsName, &tempKwargDefaultCount };

        size_t old_size = jc::nativeTempRefs.size();
        int res = init_fn(reinterpret_cast<JC2_VMContext>(this), &mctx, get_host_api());
        jc::nativeTempRefs.resize(old_size);
        if (res != 0) {
            loadedModules.erase(name);
            JC2_THROW(RuntimeError, "Extension initialization failed with code " + std::to_string(res));
        }

        for (const auto& kv : tempGlobals) {
            auto uv = GcHeap::get().allocate<ObjUpVal>();
            uv->closed = kv.second;
            uv->location = &uv->closed;
            ns->fields[kv.first] = { uv, true };
        }

        for (const auto& kv : tempNatives) {
            auto closure = GcHeap::get().allocate<ObjClosure>(
                std::vector<std::string>{}, std::vector<bool>{}, kv.first, nullptr
            );
            GcObjGuard closureGuard(closure);
            closure->nativeFn = std::make_any<NativeCallable>(kv.second);
            
            auto ait = tempArity.find(kv.first);
            auto pit = tempParamNames.find(kv.first);
            auto rit = tempRestName.find(kv.first);
            auto kwit = tempKwargNames.find(kv.first);
            auto kwnit = tempKwargsName.find(kv.first);
            auto kwdcit = tempKwargDefaultCount.find(kv.first);
            
            if (pit != tempParamNames.end()) {
                closure->paramNames = pit->second;
                for (size_t j = 0; j < closure->paramNames.size(); ++j) {
                    closure->isRef.push_back(false);
                }
            }
            if (rit != tempRestName.end()) closure->restName = rit->second;
            if (kwit != tempKwargNames.end()) closure->kwargNames = kwit->second;
            if (kwnit != tempKwargsName.end()) closure->kwargsName = kwnit->second;
            if (kwdcit != tempKwargDefaultCount.end()) closure->setKwargDefaultsFromCount(kwdcit->second);
            if (ait != tempArity.end() && !ait->second.empty()) {
                int minA = *ait->second.begin();
                int maxA = *ait->second.rbegin();
                if (closure->paramNames.empty()) {
                    for (int j = 0; j < maxA; ++j) {
                        closure->paramNames.push_back("_" + std::to_string(j));
                        closure->isRef.push_back(false);
                    }
                }
                for (int j = minA; j < maxA; ++j) {
                    closure->defaultValues.push_back(Value::uninit());
                }
            }

            auto uv = GcHeap::get().allocate<ObjUpVal>();
            uv->closed = Value(closure);
            uv->location = &uv->closed;
            ns->fields[kv.first] = { uv, true };
        }
        HelpRouter::ensureModuleHelp(baseName);
        return Value(ns);
    }

    if (!jcbPath.empty()) {
        try {
            modFn = BytecodeSerializer::loadJCB(jcbPath, this);
            executePath = jcbPath;
        } catch (const jc::Jc2Error& e) {
            if (e.errorClass == jc::err::IOErrorClass && (e.message == "MAGIC_MISMATCH" || e.message == "VERSION_MISMATCH")) {
                if (jc2Path.empty()) {
                    jc2Path = helpers::safeResolveImportPath(name + ".jc2");
                    if (!std::filesystem::is_regular_file(jc2Path)) {
                        loadedModules.erase(name);
                        JC2_THROW(RuntimeError, "Bytecode version mismatch and source file not found for '" + name + "'.");
                    }
                }
            } else {
                loadedModules.erase(name);
                throw;
            }
        }
    }

    if (!modFn && !jc2Path.empty()) {
      try {
        std::ifstream file(to_path(jc2Path));
        if (!file.is_open()) { loadedModules.erase(name); JC2_THROW(IOError, "Cannot read module script."); }
        std::string code, line;
        while (std::getline(file, line)) code += line + "\n";
        file.close();

        jc::Lexer lexer(code, jc2Path);
        auto tokens = lexer.tokenize();
        jc::Parser parser(tokens);
        auto ast = parser.parse();

        auto nsDecl = std::make_unique<NamespaceDecl>(Token(TokenType::IDENTIFIER, baseName, 0), std::move(ast));

        modFn = std::make_shared<CompiledFunction>();
        modFn->name = "<module " + baseName + ">";
        modFn->sourceFile = jc2Path;
        modFn->arity = 0;
        modFn->maxArity = 0;
        modFn->restName = "";

        Resolver resolver;
        resolver.resolve(nsDecl.get());

        IRGraph fnGraph;
        IRBuilder fnBuilder(&fnGraph, &compiledFunctions, nullptr, modFn.get(), &resolver.exprSymbols, &resolver.patternSymbols, &resolver.deleteSyms);
        fnBuilder.build(nsDecl.get());

        if (g_showIR) fnGraph.print("Module '" + baseName + "' Unoptimized");

        IROptimizer::optimize(&fnGraph);
        if (g_showIR) fnGraph.print("Module '" + baseName + "' Optimized");

        RegisterAllocator::allocate(&fnGraph);
        if (g_showIR) fnGraph.print("Module '" + baseName + "' Allocated");

        for (auto& target : fnBuilder.upvalueTargets) {
            if (target.isLocal && target.localNode) {
                IRNode* localNode = target.localNode;
                int upvalIdx = target.index;
                CompiledFunction* childFn = modFn.get();
                fnGraph.postAllocCallbacks.push_back([childFn, upvalIdx, localNode]() {
                    childFn->upvalues[upvalIdx].index = localNode->physicalReg;
                });
            }
        }

        modFn->localCount = Emitter::emit(&fnGraph, modFn->chunk);
        compiledFunctions.push_back(modFn);
        executePath = jc2Path;
      } catch (const jc::Jc2Error& e) {
          // ★ 模块编译失败：带上模块名与原始位置前缀。注意异常转成脚本实例时，
          // VM 会剥掉【以】"[Line " 开头的消息前缀（见 wrapException），故这里把
          // 模块名放在前面，位置信息得以保留。
          loadedModules.erase(name);
          JC2_THROW(SyntaxError, "In module '" + baseName + "', " + e.message);
      }
    }

    CallFrame newFrame;
    newFrame.function = modFn.get();
    newFrame.chunk = &modFn->chunk;
    newFrame.ip = 0;
    
    CallFrame* currentFrame = &frames[frameCount - 1];
    int newBase = currentFrame->registerBase + currentFrame->function->localCount + currentFrame->function->refCount;
    int newTotalCount = modFn->localCount + modFn->refCount;
    PendingFrameGuard pfg(this, newBase, newTotalCount);

    newFrame.registerBase = newBase;
    newFrame.returnRegister = 0;
    newFrame.deferBase = static_cast<int>(deferStack.size());
    newFrame.closure = nullptr;
    newFrame.selfContext = Value::none();
    newFrame.classContext = Value::none();
    
    for (int i = 0; i < modFn->localCount; ++i) {
        registers[newFrame.registerBase + i] = Value::none();
    }
    
    populateRefParams(newFrame, modFn.get());
    
    if (frameCount >= MAX_FRAMES) errCallFrameOverflow();
    int targetDepth = frameCount;
    profileFrameStart(&newFrame);
    frames[frameCount++] = newFrame;

    std::string scriptDir = from_path(to_path(executePath).parent_path());
    helpers::g_scriptDirStack.push_back(scriptDir);
    includeNamespaceStack.push_back(ns);
    Value nsVal;
    try {
        nsVal = run(targetDepth);
    } catch (...) {
        while (frameCount > targetDepth) {
            CallFrame* f = &frames[frameCount - 1];
            profileFrameEnd(f);
            int clearBase = f->registerBase;
            int clearCount = f->function->localCount + f->function->refCount;
            for (int i = 0; i < clearCount; ++i) {
                registers[clearBase + i] = Value::none();
            }
            f->selfContext = Value::none();
            f->classContext = Value::none();
            f->jitReturnSlot = Value::none();
            f->closure = nullptr;
            f->refParamsBase = -1;
            frameCount--;
        }
        includeNamespaceStack.pop_back();
        helpers::g_scriptDirStack.pop_back();
        loadedModules.erase(name);
        throw;
    }
    includeNamespaceStack.pop_back();
    helpers::g_scriptDirStack.pop_back();

    if (!nsVal.isObjType(ObjType::NAMESPACE)) {
        loadedModules.erase(name);
        JC2_THROW(RuntimeError, "Module script must not use top-level 'return'.");
    }
    ObjNamespace* returnedNs = static_cast<ObjNamespace*>(nsVal.asObj());
    mergeIncludedNamespace(ns, returnedNs);
    ns->name = displayName;
    loadedModules[name] = Value(ns);

    HelpRouter::ensureModuleHelp(baseName);
    return Value(ns);
}

void VM::execCompileTimeImport(const std::string& name) {
    // @pkg.sub：先编译 init，再编译子模块；只用于宏/语法。
    bool dottedModule = name.find('.') != std::string::npos &&
                        name.find('/') == std::string::npos &&
                        name.find('\\') == std::string::npos &&
                        !(name.size() >= 4 && name.compare(name.size() - 4, 4, ".jc2") == 0) &&
                        !(name.size() >= 4 && name.compare(name.size() - 4, 4, ".jcb") == 0) &&
                        !(name.size() >= 4 && name.compare(name.size() - 4, 4, ".dll") == 0);
    if (dottedModule) {
        size_t firstDot = name.find('.');
        std::string root = name.substr(0, firstDot);
        std::filesystem::path dir = to_path(helpers::safeResolveImportPath(root));
        if (!isPackageDir(dir)) {
            JC2_THROW(RuntimeError, "'" + root + "' is not a package (missing init.jc2).");
        }
        execCompileTimeImport(root);
        std::string rest = name.substr(firstDot + 1);
        size_t start = 0;
        while (true) {
            size_t dot = rest.find('.', start);
            std::string seg = rest.substr(start, dot == std::string::npos ? std::string::npos : dot - start);
            std::filesystem::path base = dir / seg;
            std::filesystem::path src = base; src += ".jc2";
            std::filesystem::path jcb = base; jcb += ".jcb";
            std::error_code ec;
            if (std::filesystem::is_regular_file(src, ec)) {
                execCompileTimeImport(packagePathString(src));
                dir = base;
            } else if (std::filesystem::is_regular_file(jcb, ec)) {
                execCompileTimeImport(packagePathString(jcb));
                dir = base;
            } else if (isPackageDir(base)) {
                execCompileTimeImport(packagePathString(base / "init.jc2"));
                dir = base;
            } else {
                JC2_THROW(RuntimeError, "Cannot find compile-time submodule '" + seg + "' in '" +
                                        packagePathString(dir) + "'.");
            }
            if (dot == std::string::npos) break;
            start = dot + 1;
        }
        return;
    }
    std::string baseName = from_path(to_path(name).stem());

    if (loadedModules.count(name)) {
        return;
    }

    std::string resolved = "";
    
    resolved = helpers::safeResolveImportPath(name);
    if (isPackageDir(to_path(resolved))) {
        resolved = packagePathString(to_path(resolved) / "init.jc2");
    }
    if (!std::filesystem::is_regular_file(to_path(resolved))) {
        resolved = helpers::safeResolveImportPath(name + ".jc2");
    }

    if (resolved.empty() || !std::filesystem::is_regular_file(to_path(resolved))) {
        JC2_THROW(RuntimeError, "Cannot find compile-time module '" + name + "'.");
    }

    std::ifstream file(to_path(resolved));
    if (!file.is_open()) JC2_THROW(IOError, "Cannot read compile-time module script.");
    std::string code, line;
    while (std::getline(file, line)) code += line + "\n";
    file.close();

    jc::Lexer lexer(code, resolved);
    auto tokens = lexer.tokenize();
    jc::Parser parser(tokens, resolved);
    auto ast = parser.parse();

    auto nsDecl = std::make_unique<NamespaceDecl>(Token(TokenType::IDENTIFIER, baseName, 0), std::move(ast));

    auto modFn = std::make_shared<CompiledFunction>();
    modFn->name = "<comptime " + name + ">";
    modFn->sourceFile = resolved;
    modFn->arity = 0;
    modFn->maxArity = 0;
    modFn->restName = "";

    Resolver resolver;
    resolver.resolve(nsDecl.get());

    IRGraph fnGraph;
    IRBuilder fnBuilder(&fnGraph, &compiledFunctions, nullptr, modFn.get(), &resolver.exprSymbols, &resolver.patternSymbols, &resolver.deleteSyms);
    fnBuilder.build(nsDecl.get());

    IROptimizer::optimize(&fnGraph);
    RegisterAllocator::allocate(&fnGraph);

    for (auto& target : fnBuilder.upvalueTargets) {
        if (target.isLocal && target.localNode) {
            IRNode* localNode = target.localNode;
            int upvalIdx = target.index;
            CompiledFunction* childFn = modFn.get();
            fnGraph.postAllocCallbacks.push_back([childFn, upvalIdx, localNode]() {
                childFn->upvalues[upvalIdx].index = localNode->physicalReg;
            });
        }
    }

    modFn->localCount = Emitter::emit(&fnGraph, modFn->chunk);
    compiledFunctions.push_back(modFn);

    CallFrame newFrame;
    newFrame.function = modFn.get();
    newFrame.chunk = &modFn->chunk;
    newFrame.ip = 0;
    
    int newBase = 0;
    if (frameCount > 0) {
        CallFrame* prev = &frames[frameCount - 1];
        newBase = prev->registerBase + prev->function->localCount + prev->function->refCount;
    }
    int newTotalCount = modFn->localCount + modFn->refCount;
    PendingFrameGuard pfg(this, newBase, newTotalCount);

    newFrame.registerBase = newBase;
    newFrame.returnRegister = 0;
    newFrame.deferBase = static_cast<int>(deferStack.size());
    newFrame.closure = nullptr;
    newFrame.selfContext = Value::none();
    newFrame.classContext = Value::none();
    
    for (int i = 0; i < modFn->localCount; ++i) {
        registers[newFrame.registerBase + i] = Value::none();
    }
    
    populateRefParams(newFrame, modFn.get());
    
    if (frameCount >= MAX_FRAMES) errCallFrameOverflow();
    
    int targetDepth = frameCount;
    profileFrameStart(&newFrame);
    frames[frameCount++] = newFrame;

    std::string scriptDir = from_path(to_path(resolved).parent_path());
    helpers::g_scriptDirStack.push_back(scriptDir);
    Value nsVal;
    try {
        nsVal = run(targetDepth);
        frames[frameCount].selfContext = Value::none();
        frames[frameCount].classContext = Value::none();
        frames[frameCount].jitReturnSlot = Value::none();
        frames[frameCount].closure = nullptr;
        frames[frameCount].refParamsBase = -1;
    } catch (ValueException& ex) {
        while (!exceptionHandlers.empty() && exceptionHandlers.back().frameIndex >= targetDepth) {
            exceptionHandlers.pop_back();
        }
        Value errVal = wrapException(nullptr, "Exception", ex.val);
        try { runDefersDownTo(frames[targetDepth].deferBase, &errVal); } catch (...) {}
        while (frameCount > targetDepth) {
            CallFrame* f = &frames[frameCount - 1];
            profileFrameEnd(f);
            int clearBase = f->registerBase;
            int clearCount = f->function->localCount + f->function->refCount;
            for (int i = 0; i < clearCount; ++i) {
                registers[clearBase + i] = Value::none();
            }
            f->selfContext = Value::none();
            f->classContext = Value::none();
            f->jitReturnSlot = Value::none();
            f->closure = nullptr;
            f->refParamsBase = -1;
            frameCount--;
        }
        pendingCallRefs.clear();
        helpers::g_scriptDirStack.pop_back();
        throw ValueException(errVal);
    } catch (...) {
        while (!exceptionHandlers.empty() && exceptionHandlers.back().frameIndex >= targetDepth) {
            exceptionHandlers.pop_back();
        }
        try { runDefersDownTo(frames[targetDepth].deferBase); } catch (...) {}
        while (frameCount > targetDepth) {
            CallFrame* f = &frames[frameCount - 1];
            profileFrameEnd(f);
            int clearBase = f->registerBase;
            int clearCount = f->function->localCount + f->function->refCount;
            for (int i = 0; i < clearCount; ++i) {
                registers[clearBase + i] = Value::none();
            }
            f->selfContext = Value::none();
            f->classContext = Value::none();
            f->jitReturnSlot = Value::none();
            f->closure = nullptr;
            f->refParamsBase = -1;
            frameCount--;
        }
        pendingCallRefs.clear();
        helpers::g_scriptDirStack.pop_back();
        throw;
    }
    helpers::g_scriptDirStack.pop_back();

    if (!nsVal.isObjType(ObjType::NAMESPACE)) {
        JC2_THROW(RuntimeError, "Compile-time module script must not use top-level 'return'.");
    }
    ObjNamespace* ns = static_cast<ObjNamespace*>(nsVal.asObj());
    
    for (const auto& [k, field] : ns->fields) {
        auto it = globalNames.find(k);
        if (it == globalNames.end()) {
            globalNames[k] = static_cast<uint32_t>(globals.size());
            globals.push_back(*(field.upval->location));
            globalsDataPtr = globals.data();
            if (field.isConst) constGlobals.insert(k);
            comptimeGlobals.push_back(k);
        } else {
            globals[it->second] = *(field.upval->location);
        }
    }
    
    loadedModules[name] = Value(ns);
    importedModules.insert(name);
}


}  // namespace jc


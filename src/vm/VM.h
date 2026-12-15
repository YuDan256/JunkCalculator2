#ifndef JC2_VM_H
#define JC2_VM_H

#include "Bytecode.h"
#include "../memory/Value.h"
#include "VmException.h"
#include "BuiltinRegistry.h"
#include "runtime/Profiler.h"
#include "../frontend/Token.h"
#include "../jit/backend/ExecutableMemory.h"
#include <vector>
#include <deque>
#include <unordered_map>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <utility>

namespace jc {

enum class ProtocolContinuation : uint8_t {
    None,
    Truthiness,
    NegatedTruthiness,
    BoolRetry,
    IterInit,
    Next,
    GetItemNoThrow,
    GetAttr,
    HasAttrNoThrow,
    OrderFallback,
    MappingRetry,
    CompareSign,
    CallMappingRetry,
    InvokeGetattr,
    UnpackSpread,
    ComparePredicate,
};

// A resumable operation is one closure-driven state machine. VM calls
// resume(none) for the first step and resume(result) after each dunder.
enum class StepKind : uint8_t { Done, Suspend, TaskIterator };

struct Step {
    StepKind kind = StepKind::Done;
    Value value = Value::none();

    Value receiver = Value::none();
    std::string method;
    std::vector<Value> args;
    ObjClosure* callee = nullptr;   // 直接调用脚本闭包（回调）时使用
    Value callSelf = Value::none();
    ObjTask* task = nullptr;        // TaskIterator：等待该 task 的下一次 yield
};

enum class OperationSink : uint8_t { Register, FrameReturn };

struct Continuation {
    std::function<Step(Value)> resume;
    std::function<void()> mark;

    OperationSink sink = OperationSink::Register;
    int sinkRegister = -1;
    int resumeIp = -1;
};

struct TaskExceptionHandler {
    int ip = 0;
    int errReg = 0;
    int deferBase = 0;
    bool silent = false;
    size_t includeStackDepth = 0;
};

struct TaskFrameSnapshot {
    const CompiledFunction* function = nullptr;
    const Chunk* chunk = nullptr;
    int ip = 0;
    int returnRegister = -1;
    int deferBase = 0;
    ObjClosure* closure = nullptr;
    Value selfContext = Value::none();
    Value classContext = Value::none();
    Value jitReturnSlot = Value::none();
    int registerOffset = 0;
    int registerCount = 0;
    std::vector<TaskExceptionHandler> handlers;
    int yieldRegister = -1;
    Value pendingReturnValue = Value::none();
    bool hasPendingReturn = false;
    std::shared_ptr<Continuation> operation;
    std::optional<Value> operationResult;
    int pendingDefers = 0;
    bool deferRunActive = false;
    bool exceptionDeferFrame = false;
    bool failureDeferFrame = false;
    double profileAccumMs = 0.0;
    double childTimeMs = 0.0;
    uint64_t instructionCount = 0;
};

struct TaskRefSnapshot {
    ObjUpVal* upval = nullptr;
    int relativeReg = -1;
};

struct TaskContext;

struct TaskState {
    ObjClosure* closure = nullptr;
    std::string name;
    // ★ 运行时执行状态（任务私有 arena/fiber/帧）由 TaskContext 持有。
    //   当前迁移阶段先保留 frames/registerBlock 兼容旧路径。
    TaskContext* context = nullptr;
    std::vector<TaskFrameSnapshot> frames;
    std::vector<Value> registerBlock;
    std::vector<TaskRefSnapshot> refBindings;
    std::vector<ObjClosure*> defers;
    bool started = false;
    bool running = false;
    bool done = false;
    bool failed = false;
    bool cancelled = false;
    bool cancelQueued = false;
    Value result = Value::none();
    Value error = Value::none();

    // 任务切换：等待者保存“目标 / 等待类型 / 结果写回寄存器”，目标保存“谁在等我”。
    ObjTask* resumeWaiter = nullptr;
    ObjTask* waitTarget = nullptr;
    uint8_t waitKind = 0;              // 0 none, 1 resume, 2 join, 3 iterate
    int waitDest = -1;
    Value waitResult = Value::none();
    bool waitResultReady = false;
    bool waitThrow = false;
    Value pendingSend = Value::none(); // 下一次恢复目标时要送进 yield 的值
    bool hasPendingSend = false;
};

// 任务切换通过 taskSwitchPending 标志返回控制权，不使用异常。

struct TaskSliceOutcome {
    enum class Kind { Yielded, Done, Failed, Switched };
    Kind kind = Kind::Done;
    Value value = Value::none();
};

struct PendingTaskError {
    bool active = false;
    bool isJc2 = false;
    Value value = Value::none();
    ObjClass* errorClass = nullptr;
    const char* typeName = nullptr;
    std::string message;
};

// ============================================================================
// 寄存器机调用帧 (Register Window Frame)
// ============================================================================
struct CallFrame {
    const CompiledFunction* function = nullptr;
    const Chunk* chunk = nullptr;
    int ip = 0;
    int registerBase = 0; // 寄存器窗口基址 (指向全局 registers 数组)
    int returnRegister = 0; // ★ 记录当前帧返回时，结果应写入父帧的哪个物理寄存器
    ObjClosure* closure = nullptr;
    int refParamsBase = -1;
    int deferBase = 0;
    Value selfContext = Value::none();
    Value classContext = Value::none();
    Value jitReturnSlot = Value::none(); // ★ JIT 返回值锚点，防止即时释放
    ProtocolContinuation continuation = ProtocolContinuation::None;
    int continuationResumeIp = -1;
    int continuationResumeRegister = -1;
    int continuationSign = 1;
    int continuationKwArgc = 0;
    ObjClass* continuationOwner = nullptr;
    ObjSpread* continuationSpread = nullptr;
    int continuationCompareOp = 0;
    Value pendingReturnValue = Value::none();
    bool hasPendingReturn = false;
    std::shared_ptr<Continuation> operation;
    std::optional<Value> operationResult;
    int pendingDefers = 0;
    bool deferRunActive = false;
    bool exceptionDeferFrame = false;
    bool failureDeferFrame = false;
    // ★ 该帧是「以 init 身份执行的构造帧」：返回即构造完成，需做省略初值成员的存在性检查。
    //   用帧上的布尔标记（帧是 GC 根），不额外持有 Value —— 见闸门 45。
    bool checkRequiredOnReturn = false;

    std::chrono::time_point<std::chrono::steady_clock> startTime;
    double childTimeMs = 0.0;
    uint64_t instructionCount = 0;
    double profileAccumMs = 0.0;
};

// ★ 每任务执行上下文。迁移期间与 TaskState 的旧快照字段并存。
struct FiberContext {
    void* rsp = nullptr;
    void* rbp = nullptr;
    void* rbx = nullptr;
    void* r12 = nullptr;
    void* r13 = nullptr;
    void* r14 = nullptr; // JIT frameRegs
    void* r15 = nullptr;
    void* rdi = nullptr;
    void* rsi = nullptr;
    uint32_t mxcsr = 0;
    void* stackBase = nullptr;
    void* stackLimit = nullptr;
    size_t stackSize = 0;
    uint64_t xmmPad = 0;
    unsigned char xmm6_15[160] = {};
    void (*entry)(void*) = nullptr;
    void* arg = nullptr;
};

struct TaskContext {
    // 稳定地址的 register arena 窗口；JIT r14 绑定该地址。
    Value* arena = nullptr;
    int arenaBase = 0;
    int arenaCapacity = 0;
    int arenaCommitted = 0;

    CallFrame* frames = nullptr;
    int frameCount = 0;
    int frameCapacity = 0;
    bool ownsFrames = false;

    ObjUpVal* openUpvalues = nullptr;
    std::vector<TaskExceptionHandler> exceptionHandlers;
    std::vector<ObjClosure*> deferStack;

    FiberContext fiber;
};
struct PendingRef {
    int argIndex = 0;
    ObjUpVal* upval = nullptr;
    bool isConst = false;
};

// One explicit language-level invocation.  The return sink is either a caller
// register (normal CALL) or a value boundary (dunder/internal invocation).
struct ReturnSink {
    enum class Kind { Value, Register };
    Kind kind = Kind::Value;
    int registerIndex = -1;
};

struct Invocation {
    int fnIdx = -1;
    ObjClosure* closure = nullptr;
    Value self = Value::none();
    Value ownerClass = Value::none();
    std::vector<Value> args;
    ReturnSink sink;
    ProtocolContinuation continuation = ProtocolContinuation::None;
    int continuationResumeIp = -1;
    int continuationResumeRegister = -1;
    int continuationSign = 1;
    int continuationKwArgc = 0;
    ObjClass* continuationOwner = nullptr;
    ObjSpread* continuationSpread = nullptr;
    int continuationCompareOp = 0;
};

// ============================================================================
// 寄存器虚拟机核心引擎
// ============================================================================
    enum class LookupContainer : uint8_t { Dict, Set };
    enum class LookupMode : uint8_t { Find, Insert, Erase, Discard, Has, Get };

class VM {
private:
    // 统一地址空间：100万个槽位，足以容纳极深的调用栈和海量的溢出槽
    static constexpr int MAX_REGISTERS = 1024 * 1024;
    static constexpr int MAX_FRAMES = 1024;
    // 每任务 arena 初始提交容量（Value 数）；reserve 更大，按需 commit。
    static constexpr int TASK_ARENA_CAPACITY = 8 * 1024;
    static constexpr int TASK_ARENA_RESERVE = 1024 * 1024;

    Value* registers = nullptr;
    Value* baseRegisters = nullptr;
    ObjTask* runningTask = nullptr;
    TaskContext* activeTaskContext = nullptr;

    struct FrameSwitchGuard {
        VM* vm;
        TaskContext* prev;
        TaskContext* target;
        CallFrame* prevFrames;
        int prevCount;
        FrameSwitchGuard(VM* v, TaskContext* p, TaskContext* t)
            : vm(v), prev(p), target(t), prevFrames(v->frames), prevCount(v->frameCount) {
            if (prev) {
                prev->frames = vm->frames;
                prev->frameCount = vm->frameCount;
            }
            vm->frames = target->frames;
            vm->frameCount = target->frameCount;
            vm->activeTaskContext = target;
        }
        ~FrameSwitchGuard() {
            if (target) target->frameCount = vm->frameCount;
            vm->frames = prevFrames;
            vm->frameCount = prevCount;
            vm->activeTaskContext = prev;
        }
    };
    ObjTask* mainTaskRef = nullptr;   // 主脚本任务：只有它的执行允许进入 JIT
    bool scriptCanSuspend = false;    // 本次脚本的调用树里出现 YIELD：整段脚本不进入 JIT
    size_t compiledMark = 0;         // 上一次 execute 结束时已编译函数的数量，用于界定本次脚本的函数
    int taskRootDepth = 0;
    bool taskYielded = false;
    bool taskSwitchPending = false;
    ObjTask* pendingSwitchTask = nullptr;
    Value taskYieldValue = Value::none();
    bool cancelingTask = false;
    bool shuttingDown = false;   // ★ shutdown() 期间：chunk 常量也要作为 GC 根
    CallFrame* frames = nullptr;

    std::vector<Value> globals;
    Value* globalsDataPtr = nullptr;
    std::unordered_map<std::string, uint32_t> globalNames;
    std::unordered_set<std::string> constGlobals;
    std::unordered_map<std::string, Value> loadedModules;
    std::unordered_map<std::string, Value> builtinModules;
    std::unordered_set<std::string> importedModules;

    std::vector<std::shared_ptr<CompiledFunction>> compiledFunctions;
    // ★ 每轮 GC 内的 finalize 查找缓存：键是实例的类。同一类的多个不可达实例只查一次
    //   沿父类链的 <finalize>，而不是每个实例各查一遍（实测 2 万实例、5 层继承时
    //   GC 慢约 60%）。在 markCallback 开头清空，因此不跨轮、也就不存在"类定义中途
    //   缓存了 false、之后又通过 METHOD 加上 <finalize>"这种陈旧失效风险。
    std::unordered_map<const ObjClass*, bool> finalizerClassCache;
    std::unordered_map<int, std::shared_ptr<jit::ExecutableMemory>> jitCompiledCode;
    std::unordered_map<int, void*> jitEntryPoints;

    // ★ JIT OSR Profiling (Step 79)
    std::unordered_map<int, std::unordered_map<int, std::shared_ptr<jit::ExecutableMemory>>> osrCompiledCode;
    std::unordered_map<int, std::unordered_map<int, void*>> osrEntryPoints;
    // Reused CompiledFunction slots for <script> execution. One slot per
    // nesting depth, so REPL/eval does not append a new function forever.
    std::vector<int> scriptFnSlots;
    int scriptExecuteDepth = 0;
    void compileForOSR(int fnIdx, int loopHeaderIp);

    std::vector<PendingRef> pendingCallRefs;
    std::vector<ObjClosure*> deferStack;
    void runDefersDownTo(int targetBase, Value* currentException = nullptr);

    std::unordered_map<std::string, NativeCallable> nativeBuiltins;
    std::unordered_map<std::string, std::vector<std::string>> builtinParamNames;
    std::unordered_map<std::string, int> builtinDefaultCount;
    std::unordered_map<std::string, std::string> builtinRestName;
    std::unordered_map<std::string, std::vector<std::string>> builtinKwargNames;
    std::unordered_map<std::string, std::string> builtinKwargsName;
    std::unordered_map<std::string, int> builtinKwargDefaultCount;
    std::unordered_map<std::string, std::vector<std::string>> builtinKwargDefaultValueTexts;
    std::unordered_map<std::string, std::vector<TypeSig>> builtinParamTypes;
    std::unordered_map<std::string, TypeSig> builtinReturnType;
    std::unordered_map<std::string, Value> builtinClosures;
    std::unordered_map<std::string, Value> builtinValues;
    // CAS numeric evaluator, installed by BuiltinRegistry after CAS setup.
    // This is an explicit internal hook; numeric converters must not look up
    // user-visible globals such as "evalf".
    std::function<Value(const Value&)> symbolicNumericEvaluator;

    ObjUpVal* openUpvalues = nullptr;
    void closeUpvalues(int lastRegIndex);
    ObjUpVal* captureUpvalue(int regIndex);

public:
    int frameCount = 0;
    bool canSilentUnwind() const;
    ObjUpVal* captureUpvaluePublic(int regIndex) { return captureUpvalue(regIndex); }

private:
    struct ExceptionHandler {
        int frameIndex = 0;
        int ip = 0;
        int registerBase = 0;
        int errReg = 0;
        int deferBase = 0;
        bool silent = false;
        size_t includeStackDepth = 0;
    };
    std::vector<ExceptionHandler> exceptionHandlers;
    struct PendingExceptionUnwind {
        bool active = false;
        Value error = Value::none();
        ExceptionHandler handler;
    };
    PendingExceptionUnwind pendingExceptionUnwind;
    bool taskFailureActive = false;
    Value taskFailureError = Value::none();
    bool scheduleTaskFailureDefer(const Value& error);
    bool continueTaskFailureDefer();
    bool scheduleExceptionDefer();
    void finishExceptionUnwind();
    bool suppressDeferException(const Value& error);
    std::unordered_set<std::string> loadingPackages;
    std::vector<ObjNamespace*> includeNamespaceStack;

    int currentTargetFrameDepth = 0;

    int pendingFrameBase = -1;
    int pendingFrameCount = 0;
    int suppressGetattrOp = -1;
    int suppressOrderLtOp = -1;
    int suppressMappingOp = -1;
    bool hasOverrideInvoke = false;
    Value overrideInvokeValue = Value::none();
    ObjClass* overrideInvokeOwner = nullptr;

    struct PendingFrameGuard {
        VM* vm;
        int oldBase;
        int oldCount;
        PendingFrameGuard(VM* v, int base, int count) : vm(v), oldBase(v->pendingFrameBase), oldCount(v->pendingFrameCount) {
            vm->pendingFrameBase = base;
            vm->pendingFrameCount = count;
        }
        ~PendingFrameGuard() {
            vm->pendingFrameBase = oldBase;
            vm->pendingFrameCount = oldCount;
        }
    };

    Profiler profiler;
    void profileFrameStart(CallFrame* frame);
    void profileFrameEnd(CallFrame* frame);
    void profilePauseTaskFrames();
    void profileResumeTaskFrames();
    void profileDroppedTaskFrames(TaskState* state);

    bool handleExceptionUnwind(Value* errValPtr);
    std::string buildStackTrace() const;
public:
    Value wrapException(ObjClass* errorClass, const char* typeName, Value val);

    // ★ trait 组合：私有成员（local 方法/字段）查找。
    // 私有成员按「定义它的类的 classId」混淆存储（trait 的 local 成员保留 trait 自己的
    // classId），而调用点的 classId 未必是那个类；因此这里传入**未混淆的私有成员名**，
    // 由本函数按确定性优先级枚举候选 owner 类（lexical 词法定义类 → cls 当前上下文 →
    // 实例实际类及其祖先链与各自 trait 表），每个候选都用其自身 classId 做**精确**查找。
    // 全程无后缀/模糊匹配，结果与容器遍历顺序无关。
    // foundIn 可选：返回命中的 owner 类（用于把绑定闭包的 classContext 指向正确的作用域）。
    static bool findPrivateMember(ObjClass* cls, ObjInstance* inst, const std::string& name,
                                  Value*& foundVal, PropFlags& foundFlags,
                                  ObjClass* lexical = nullptr, ObjClass** foundIn = nullptr,
                                  bool allowFieldDecl = false);
    static bool findPrivateMember(const Value& obj, const std::string& name,
                                  Value*& foundVal, PropFlags& foundFlags,
                                  ObjClass* lexical = nullptr, ObjClass** foundIn = nullptr);

    // ★ 字段默认值初始化（见 Bytecode.h 的 JC2_FIELD_INIT_NAME）。
    // 沿「祖先类 → 本类」顺序执行各级自己的字段初始化器；每一级内部先跑该级 trait 表里的
    // 初始化器（trait 声明顺序，后者覆盖先者），再跑该级自身的成员初始化器。
    // runFieldInitializers 需要当前已有一个活动帧（内部通过 callVMFunction 调用）。
    static ObjClosure* findInitMethod(ObjClass* cls);
    void runFieldInitializers(ObjClass* cls, const Value& self);
    void runFieldInitializersAndInit(ObjClass* cls, const Value& self, const std::vector<Value>& initArgs);
    // ★ 构造收口检查：省略初值的成员（类体只写名字、没有 = expr）必须已由构造期赋值
    void checkRequiredMembersInitialized(ObjClass* cls, const Value& self);


    // ★ 构造快照（docs/OOP_MODEL_DESIGN.md §2.4）：类体里的每个成员定义 = 构造时对这个实例
    //   求值一次。把类上的实例成员模板抄进刚造好的实例：没有捕获的闭包抄指针（可观察等价，
    //   函数对象身份不保证每实例不同）；有捕获的每实例新建一份，共享同一批 upvalue。
    //   必须在 runFieldInitializers 之前调用，让字段初始化器里的赋值走"覆盖"分支。
    static ObjClosure* copyClosureTemplate(const ObjClosure* src);
    void snapshotMembers(ObjClass* cls, const Value& self);
private:
    std::string formatException(const Value& errVal);

    // explicitSelf：调用点提供的接收者（隐藏通道 self）。普通调用没有 receiver。
    void execCall(int calleeReg, int argc, int kwArgc, int dstReg, bool isTailCall = false,
                  Value explicitSelf = Value::none(), int resumeIp = -1);
    void populateRefParams(CallFrame& newFrame, const CompiledFunction* fn);

    Value execImport(std::string name, bool packagePath = false);
    Value execPackageImport(const std::string& name);

    // 可恢复的键查找（定义见 VM.cpp）：字典与集合共用一套状态机。只有涉及实例键或
    // 实例元素的查找才走这条路，原始值仍走同步快路径。
    struct KeyLookup;
    bool lookupNeedsContinuation(LookupContainer kind, const Value& container, const Value& key) const;
    void startKeyLookupFrame(CallFrame* frame, LookupContainer kind, const Value& container,
                             const Value& key, const Value& value, LookupMode mode,
                             bool noThrow, int sinkRegister, int resumeIp);
    // 把被调方的返回值交给挂起在调用者帧上的操作。所有从被调方返回并弹帧的路径
    // （RETURN 与四种尾调用）都必须经过这里，否则挂起的查找会拿到空输入。
    void deliverToOperationOwner(const Value& result);

    // 可恢复的协议调用：len / str / print。参数是实例且协议方法是脚本函数时，
    // 由状态机接管；print 要等所有参数的 __str__ 完成后一次性输出。
    struct ProtocolCall;

    struct DunderCall;
    struct IterCollect;
    struct DictMemberOp;
    struct ContainerInsertOp;
    struct ListContainsOp;
    struct ListScanOp;
    struct SetAlgebraOp;
    struct ListUniqueOp;
    struct CompareOp;
    struct OrderOp;
    struct JoinOp;
    struct ToArrayOp;
    struct ApplyOp;
    struct TruthinessOp;
    struct CallbackOp;
    enum class ProtocolKind : uint8_t { Len, Str, Print, Format };


public:
    Value run(int targetFrameDepth = 0);
    // 直接渲染一个值：走与语言 str 相同的 RenderOperation（含脚本 __str__），
    // 但不经过 lexer/parser/compiler，也不读写 ANS 全局。
    Value renderValue(const Value& value);
    std::vector<std::shared_ptr<Continuation>> externalOperations;
    void execInvoke(int a, int b, int kwArgc, uint32_t icIdx, bool isTailCall, int fbType, bool isPrivate = false, int opIp = -1);
    // ★ 原生方法的 operation factory：注册表按闭包登记，调用路径据此决定这次调用
    //   是“直接执行”还是“压入操作帧”。没有标志位参与路由。
    std::unordered_map<ObjClosure*, std::function<std::shared_ptr<Continuation>(const Value&, const std::vector<Value>&)>> nativeOperationFactories;
    void registerSetMethodOperation(ObjClosure* closure, LookupMode mode);
    std::unordered_map<std::string, std::function<std::shared_ptr<Continuation>(const std::vector<Value>&)>> nameOperationFactories;
    std::shared_ptr<Continuation> makeProtocolOperation(ProtocolKind kind, std::vector<Value> items, std::string sep, std::string end);
    std::shared_ptr<Continuation> makeRenderOperation(std::vector<Value> items, PrintOptions options,
                                                       bool printMode, std::string sep, std::string end);
    Step dispatchDunder(const Value& receiver, const std::string& method,
                        const std::vector<Value>& args, bool& found);
    std::shared_ptr<Continuation> makeFormatOperation(const std::string& fmt, std::vector<Value> items);
    std::shared_ptr<Continuation> makeDunderOperation(const Value& target, const std::string& method, std::vector<Value> args, int postprocess = 0);
    std::shared_ptr<Continuation> makeIterCollectOperation(const Value& target, bool toSet);
    std::shared_ptr<Continuation> makeToArrayOperation(const Value& target);
    std::shared_ptr<Continuation> makeApplyOperation(const Value& self, const std::vector<Value>& args);
    void registerApplyOperation(ObjClosure* closure);
    std::shared_ptr<Continuation> makeDictMemberOperation(int kind, const Value& self, const std::vector<Value>& args);
    void registerDictMemberOperation(ObjClosure* closure, int kind);
    std::shared_ptr<Continuation> makeContainerInsertOperation(bool isSet, const Value& container, std::vector<Value> keys, std::vector<Value> values);
    std::shared_ptr<Continuation> makeListContainsOperation(const Value& list, const Value& needle);
    std::shared_ptr<Continuation> makeListScanOperation(int kind, const Value& list, const Value& needle);
    void registerListScanOperation(ObjClosure* closure, int kind);
    std::shared_ptr<Continuation> makeSetAlgebraOperation(int kind, const Value& a, const Value& b);
    void registerSetAlgebraOperation(ObjClosure* closure, int kind);
    std::shared_ptr<Continuation> makeListUniqueOperation(const Value& list);
    void registerListUniqueOperation(ObjClosure* closure);
    std::shared_ptr<Continuation> makeOrderOperation(int kind, const Value& self, const std::vector<Value>& args);
    void registerOrderOperation(ObjClosure* closure, int kind);
    std::shared_ptr<Continuation> makeCallbackOperation(int kind, const Value& self, const std::vector<Value>& args);
    void registerCallbackOperation(ObjClosure* closure, int kind);
    std::shared_ptr<Continuation> makeTruthinessOperation(int kind, const std::vector<Value>& args);
    std::shared_ptr<Continuation> makeJoinOperation(const Value& self, const std::vector<Value>& args);
    void registerJoinOperation(ObjClosure* closure);
    void registerLenMethodOperation(ObjClosure* closure);
    void execSuperInvoke(int a, int b, int kwArgc, uint32_t nameIdx, bool isTailCall);

    enum class AssertContext { Param, Return, Variable };
    void assertTypeMatches(const Value& val, const Value& typeObj, AssertContext ctx, const std::string& name);
    void execAssertParamType(const Value& val, int paramIdx, uint32_t nameIdx);
    void execAssertReturnType(const Value& val);
    void execAssertType(const Value& val, const Value& typeObj, uint32_t nameIdx);

    std::vector<Value> alignArguments(int posArgc, int kwArgc, Value* argsBase, const std::vector<std::string>& paramNames, const std::string& restName, const std::vector<std::string>& kwargNames, const std::string& kwargsName, Value explicitSelf = Value::none(), const std::vector<bool>& kwargHasDefault = {}, int* outPosArgc = nullptr);

    // 直接调用可调用类型（TypeDef）的 converter：arity 检查 + kwarg 对齐 + 调 converter
    Value callTypeConverter(ObjTypeDef* td, int posArgc, int kwArgc, Value* argsBase);

    std::string getTypeName(const Value& val);

public:
    Value jit_exception_value = Value::none();
    // ★ JIT GC pin 列表：callout 期间由 jc2_jit_gc_pin 记录 +1 的纯数据对象，jc2_jit_gc_unpin 时 -1
    std::vector<Obj*> jitPinList;
    // ★ JIT 临时根列表：callout 期间需要保命的容器/字符串。不能借用 markObj——
    //   标记位只在回收内部有效，在回收之外设置会让随后一次回收跳过该对象的子对象。
    std::vector<Obj*> jitRootList;
    bool evaluateTruthiness(const Value& val);
    bool checkValueType(const Value& val, ObjTypeDef* td);
    bool opIn(Value needle, Value haystack);
    Value opMatchType(Value val, Value typeVal);
    Value opIsSubset(Value a, Value b);
    Value opIterInit(Value iterable, uint8_t destructFlag);
    Value opIterNext(Value stateVal);
    Value importModule(const std::string& name) { return execImport(name); }
    std::pair<ObjClosure*, ObjClass*> findDunder(const Value& val, const std::string& name);
    Value callDunder(const Value& obj, ObjClosure* method, ObjClass* ownerClass, const std::vector<Value>& args);
    // JIT 辅助：该容器操作是否需要交给解释器的可恢复路径。纯查询，无副作用。
    bool needsResumableLookup(const Value& container, const Value& key) const;
    Value resumeTask(ObjTask* task, bool send, Value value);
    Value joinTask(ObjTask* task);
    bool allocateTaskArena(TaskContext* ctx, int capacity);
    bool ensureTaskArena(TaskContext* ctx, int neededValues);
    void releaseTaskArena(TaskContext* ctx);
    bool allocateTaskFrames(TaskContext* ctx, int capacity);
    void releaseTaskFrames(TaskContext* ctx);
    void cancelTask(ObjTask* task);
    void suspendTask(ObjTask* task, const Value& yielded, int yieldRegister);
    void restoreTaskFrames(ObjTask* task);

    // 任务驱动器：任务切换只在解释器帧之间发生，不再用 C++ 栈递归。
    TaskSliceOutcome runTaskSlice(ObjTask* task, bool send, Value value, int destOverride);
    Value driveTask(ObjTask* task, bool send, Value value, bool stopOnYield);
    Value driveTaskFrom(ObjTask* entry, ObjTask* start, bool send, Value value, bool stopOnYield);
    Value requestTaskResume(ObjTask* task, Value value);
    Value requestTaskJoin(ObjTask* task);
    Value requestTaskIterator(ObjTask* task);
    void requestTaskIteratorOperation(ObjTask* task);
    void suspendTaskForSwitch(ObjTask* task, ObjTask* target, uint8_t kind, int dest, Value send);
    void wakeTaskWaiter(ObjTask* waiter, Value value, bool throwError);
    int currentCallDest = -1;
    std::vector<ObjTask*> cancelWork;
    PendingTaskError pendingTaskError;
    // ★ 三向比较：__cmp__ / __rcmp__ 优先，内建可排序类型兜底；返回 -1/0/1。
    int compareValues(const Value& a, const Value& b);
    bool hasCmpProtocol(const Value& v);
    static int compareResultSign(const Value& r, const std::string& who);
    VM();
    ~VM();

    void shutdown() {
        clearGlobals();
        // ★ 停机标记：最后一轮 GC 需要把 chunk 常量也当作根（见 VM.cpp 的 markCallback）
        shuttingDown = true;
        builtinModules.clear();
        loadedModules.clear();
        builtinValues.clear();
        pendingCallRefs.clear();
        // ★ 先清空寄存器与异常槽，再跑最后一轮 GC。GC 会释放"只被寄存器引用"的对象，
        //   而寄存器数组要到 VM 析构时才 delete[]；若槽位里还留着指向已释放对象的 Value，
        //   ~Value 就会对已释放内存做 releaseObj（实测 --jit 跑整套测试偶发 0xC0000005）。
        if (registers) {
            for (int i = 0; i < MAX_REGISTERS; ++i) registers[i] = Value::none();
        }
        // ★ 帧数组同样要断根：markCallback 只遍历 [0, frameCount)，而 frames[] 里
        //   已经弹出的槽位仍留着旧 Value（selfContext / classContext / jitReturnSlot）。
        //   GC 释放这些对象后，~VM 的 delete[] frames 会再对已释放内存做 releaseObj。
        //   与寄存器同理，必须在最后一轮 GC 之前清空。
        if (frames) {
            for (int i = 0; i < MAX_FRAMES; ++i) {
                frames[i].selfContext = Value::none();
                frames[i].classContext = Value::none();
                frames[i].jitReturnSlot = Value::none();
                frames[i].closure = nullptr;
                // ★ 操作持有 Value（键、目标、已渲染片段），同样要先断根：
                //   否则最后一轮 GC 释放这些对象后，~VM 销毁 frames 时会对已释放内存
                //   做 releaseObj。
                frames[i].operation.reset();
                frames[i].operationResult.reset();
            }
        }
        // The caller has unwound before shutdown; do not let the final GC
        // traverse frames left behind by an interrupted run.
        frameCount = 0;
        jit_exception_value = Value::none();
        // ★ 这一轮 GC 的目的：clearGlobals() 已断开 globals / openUpvalues / deferStack
        //   这些用户根，仍然存活的 finalize 对象都已不可达，跑一轮就能把 close/free 补上
        //   （否则持有 FILE*/socket/裸指针的对象在正常退出时永远不会被 finalize）。
        //   必须放在 compiledFunctions.clear() 之前：bytecode 的 finalize 方法要按
        //   compiledFnIndex 取回函数体，提前清空会越界。残留帧若存在（异常退出路径），
        //   GC 的 markCallback 会照常遍历它们，故这里不动帧。
        // 第一轮：常量仍完整，finalizer 里的 GET_GLOBAL 等指令能正常工作。
        GcHeap::get().collectGarbage();

        // ★ 显式析构 chunk 里的 Value。它们必须在对象被释放前断开：释放常量只减 refCount
        //   （此时对象都还活着，安全）；否则第二轮 GC 释放对象后，compiledFunctions.clear()
        //   析构这些 Value 就会对已释放内存 releaseObj。
        for (auto& fn : compiledFunctions) {
            for (auto& v : fn->chunk.constants) v = Value::none();
            for (auto& ic : fn->chunk.inlineCaches) {
                ic.cachedMethod = nullptr;
                ic.cachedClass = nullptr;
                ic.cachedGlobalSlot = -1;
            }
        }

        // 第二轮：现在所有对象都已是垃圾，正常 sweep 把它们全部回收（含终结器队列里
        //   上一轮被标记保活、已经跑过 finalize 的对象）。
        shuttingDown = false;
        GcHeap::get().collectGarbage();
        compiledFunctions.clear();
    }

    void clearAllGlobalICs() {
        for (auto& fn : compiledFunctions) {
            for (auto& ic : fn->chunk.inlineCaches) {
                ic.cachedGlobalSlot = -1;
                ic.cachedClass = nullptr;
            }
        }
    }

    void clearGlobals() {
        globals.clear();
        globalsDataPtr = globals.data();
        globalNames.clear();
        constGlobals.clear();
        importedModules.clear();
        loadedModules = builtinModules;
        // ★ 内建闭包即将被释放：先按指针移除它们的操作工厂条目，否则工厂表会留下
        //   悬空键；后续文件创建的类方法复用这些地址后会误命中工厂，挂上错误操作。
        for (auto& [name, val] : builtinClosures) {
            if (!val.isFunctionClosure()) continue;
            ObjClosure* c = val.asFunction();
            nativeOperationFactories.erase(c);
        }
        builtinClosures.clear();
        openUpvalues = nullptr;
        deferStack.clear();
        comptimeGlobals.clear();
        clearAllGlobalICs();
    }

    int parsingDepth = 0;
    int nonSuspendableDepth = 0;
    const char* nonSuspendableContext = nullptr;
    std::vector<std::string> comptimeGlobals;
    void cleanupComptimeGlobals(size_t restoreToSize) {
        while (comptimeGlobals.size() > restoreToSize) {
            removeGlobal(comptimeGlobals.back());
            comptimeGlobals.pop_back();
        }
    }

    void removeGlobal(const std::string& name) {
        auto it = globalNames.find(name);
        if (it != globalNames.end()) {
            globals[it->second] = Value::none();
            globalNames.erase(it);
        }
        constGlobals.erase(name);
        clearAllGlobalICs();
    }

    size_t includeStackDepth() const { return includeNamespaceStack.size(); }
    void restoreIncludeStack(size_t depth) {
        if (includeNamespaceStack.size() > depth) includeNamespaceStack.resize(depth);
    }
    void restoreTransientState(size_t depth) {
        restoreIncludeStack(depth);
        pendingCallRefs.clear();
    }

    Value readUpvalue(ObjUpVal* uv) const {
        return (uv && uv->isGlobalRef) ? globals[uv->globalSlot] : *uv->location;
    }
    void writeUpvalue(ObjUpVal* uv, const Value& val) {
        if (uv && uv->isGlobalRef) globals[uv->globalSlot] = val;
        else *uv->location = val;
    }

    std::unordered_map<std::string, Value> getGlobals() const {
        std::unordered_map<std::string, Value> res;
        for (const auto& [k, v] : globalNames) res[k] = globals[v];
        return res;
    }

    Value getGlobal(const std::string& name) const {
        auto it = globalNames.find(name);
        if (it != globalNames.end()) {
            return globals[it->second];
        }
        return Value::none();
    }

    // ★ JIT callout 用：精确判断全局名是否存在（含值为 none 的已定义全局）
    bool hasGlobal(const std::string& name) const {
        return globalNames.find(name) != globalNames.end();
    }

    // ★ JIT callout 用：DEFINE_CONST_GLOBAL 标记 const 全局
    void setConstGlobal(const std::string& name) {
        constGlobals.insert(name);
    }

    // 读全局变量，含 builtin 回退；不存在则抛 undefined（state standalone 定义时捕获用）
    Value getGlobalChecked(const std::string& name);

    // ★ REPL 增量编译：暴露 const 全局名集合给 Resolver
    const std::unordered_set<std::string>& getConstGlobals() const { return constGlobals; }

    void setGlobalSlot(uint32_t slot, const Value& val) {
        if (slot < globals.size()) globals[slot] = val;
    }

    void setGlobal(const std::string& name, const Value& val) {
        auto it = globalNames.find(name);
        if (it != globalNames.end()) {
            globals[it->second] = val;
        } else {
            globalNames[name] = static_cast<uint32_t>(globals.size());
            globals.push_back(val);
            globalsDataPtr = globals.data();
        }
    }

    void registerBuiltin(const std::string& name, NativeCallable fn, std::vector<std::string> paramNames = {}, std::string restName = "", std::vector<std::string> kwargNames = {}, std::string kwargsName = "", int kwargDefaultCount = 0, std::vector<std::string> kwargDefaultValueTexts = {}, std::vector<TypeSig> paramTypes = {}, TypeSig returnType = TypeSig(), int defaultCount = 0);
    void setSymbolicNumericEvaluator(std::function<Value(const Value&)> fn) {
        symbolicNumericEvaluator = std::move(fn);
    }
    Value getBuiltinClosure(const std::string& name);
    void registerBuiltinValue(const std::string& name, const Value& val) { builtinValues[name] = val; }
    void injectModule(const std::string& name, const Value& moduleVal) {
        loadedModules[name] = moduleVal;
        builtinModules[name] = moduleVal;
    }
    const std::unordered_map<std::string, Value>& getLoadedModules() const { return loadedModules; }
    // 实际 import 过的模块名（不含仅注册的内建模块），已排序。
    std::vector<std::string> getImportedModuleNames() const {
        std::vector<std::string> names(importedModules.begin(), importedModules.end());
        std::sort(names.begin(), names.end());
        return names;
    }
    Value getBuiltinValue(const std::string& name) const {
        auto it = builtinValues.find(name);
        return it != builtinValues.end() ? it->second : Value::none();
    }
    const std::unordered_map<std::string, NativeCallable>& getNativeBuiltins() const { return nativeBuiltins; }
    const std::unordered_map<std::string, std::vector<std::string>>& getBuiltinParamNames() const { return builtinParamNames; }
    const std::unordered_map<std::string, int>& getBuiltinDefaultCount() const { return builtinDefaultCount; }
    const std::unordered_map<std::string, std::string>& getBuiltinRestName() const { return builtinRestName; }
    bool builtinAcceptsArgc(const std::string& name, int argc) const {
        auto p = builtinParamNames.find(name);
        if (p == builtinParamNames.end()) return true;
        int maxA = static_cast<int>(p->second.size());
        int def = 0;
        auto d = builtinDefaultCount.find(name);
        if (d != builtinDefaultCount.end()) def = d->second;
        int minA = maxA - def;
        auto r = builtinRestName.find(name);
        bool hasRest = r != builtinRestName.end() && !r->second.empty();
        if (hasRest) return argc >= minA;
        return argc >= minA && argc <= maxA;
    }
    std::string builtinArityDescription(const std::string& name) const {
        auto p = builtinParamNames.find(name);
        int maxA = p == builtinParamNames.end() ? 0 : static_cast<int>(p->second.size());
        int def = 0;
        auto d = builtinDefaultCount.find(name);
        if (d != builtinDefaultCount.end()) def = d->second;
        int minA = maxA - def;
        auto r = builtinRestName.find(name);
        bool hasRest = r != builtinRestName.end() && !r->second.empty();
        if (hasRest) return "at least " + std::to_string(minA);
        if (minA == maxA) return std::to_string(minA);
        return std::to_string(minA) + " to " + std::to_string(maxA);
    }
    const std::unordered_map<std::string, std::vector<std::string>>& getBuiltinKwargNames() const { return builtinKwargNames; }
    const std::unordered_map<std::string, std::string>& getBuiltinKwargsName() const { return builtinKwargsName; }
    const std::unordered_map<std::string, int>& getBuiltinKwargDefaultCount() const { return builtinKwargDefaultCount; }
    const std::unordered_map<std::string, Value>& getBuiltinModules() const { return builtinModules; }
    const std::unordered_map<std::string, std::vector<TypeSig>>& getBuiltinParamTypes() const { return builtinParamTypes; }
    const std::unordered_map<std::string, TypeSig>& getBuiltinReturnType() const { return builtinReturnType; }

    void* getJitEntryPoint(int fnIdx) const {
        auto it = jitEntryPoints.find(fnIdx);
        return it != jitEntryPoints.end() ? it->second : nullptr;
    }

    // ★ 当 self 上的容器属性（LIST/DICT）被替换时，失效所有 JIT 代码。
    // 因为 JIT/OSR 循环的迭代状态可能持有旧容器的悬垂引用，若不失效，
    // 关卡转换后旧容器被 GC 回收，循环继续遍历旧容器导致 use-after-free。
    void invalidateJIT();
    void invalidateJITOnContainerReplace(const Value& oldVal, const Value& newVal);

    void setCompiledFunctions(const std::vector<std::shared_ptr<CompiledFunction>>& fns) {
        compiledFunctions = fns;
    }

    std::vector<std::shared_ptr<CompiledFunction>>& getCompiledFunctions() {
        return compiledFunctions;
    }

    Value execute(const Chunk& mainChunk, int localCount, const std::string& sourceFile = "");
    void execCompileTimeImport(const std::string& name);

    Value makeTokenInstance(const Token& t);

    ObjClass* listProto = nullptr;
    ObjClass* taskProto = nullptr;
    ObjClass* dictProto = nullptr;
    ObjClass* setProto = nullptr;
    ObjClass* stringProto = nullptr;
    ObjClass* matrixProto = nullptr;
    ObjClass* instanceProto = nullptr;
    ObjClass* namespaceProto = nullptr;
    ObjClass* classProto = nullptr;
    ObjClass* exceptionClass = nullptr;

    static inline VM* activeVM = nullptr;
    Value callVMFunction(int fnIdx, const std::vector<Value>& args, ObjClosure* closure = nullptr, Value explicitSelf = Value::none(), Value explicitClass = Value::none());
    int pushInvocationFrame(const Invocation& invocation, int rootBase = -1);
    bool scheduleProtocolDunder(const Value& self, ObjClosure* method, ObjClass* owner,
                                std::vector<Value> args, int dst,
                                ProtocolContinuation continuation, int& outDepth,
                                int resumeIp = -1, int resumeRegister = -1, int sign = 1,
                                int retryKwArgc = 0, ObjSpread* spread = nullptr, int compareOp = 0);
    Value invoke(const Invocation& invocation);
    Value makeIteratorState(const Value& iterObj);
    Value taskIteratorInit(ObjTask* task);

    void triggerDebugger();
    CallFrame* currentDebuggerFrame = nullptr;

    CallFrame* getCurrentFrame() { return frameCount > 0 ? &frames[frameCount - 1] : nullptr; }
    Value* getRegisters() { return registers; }

    void printProfileInfo() { profiler.print(); }
    void profileBeginRun() { profiler.beginRun(); }
    void profileAddParseCompile(double ms) { profiler.addParseCompile(ms); }
    Profiler& profile() { return profiler; }
    void clearProfileData() { profiler.clear(); }

    struct WatchPoint {
        int reg = -1;
        std::string op;
        double val = 0.0;
    };
    std::vector<WatchPoint> watchpoints;
    std::set<int> breakpoints;
};

// JIT Runtime Helpers (Step 84)
// invoke 的编译时常量打包：callout 只传 values 数组 + 指向此结构的指针，
// 避免在变长 callout 里传 6 个固定参数（其中 5 个都是编译时常量）。
struct JitInvokeInfo {
    uint32_t objReg;
    uint32_t argc;
    uint32_t icIdx;
    uint32_t isPrivate;
    int32_t fbType;
    const Chunk* chunk;
};
inline std::deque<JitInvokeInfo>& jitInvokeInfos() {
    static std::deque<JitInvokeInfo> infos;
    return infos;
}
struct JitSuperInvokeInfo {
    uint32_t objReg;
    uint32_t argc;
    uint32_t nameIdx;
    const Chunk* chunk;
};
inline std::deque<JitSuperInvokeInfo>& jitSuperInvokeInfos() {
    static std::deque<JitSuperInvokeInfo> infos;
    return infos;
}
uint64_t jc2_jit_build_list(uint64_t* values, uint32_t count);
uint64_t jc2_jit_build_dict(uint64_t* values, uint32_t count);
uint64_t jc2_jit_build_set(uint64_t* values, uint32_t count);
// JIT 守卫谓词：返回 1 表示该操作需要解释器的可恢复路径，调用方应去优化。
uint64_t jc2_jit_lookup_needs(uint64_t container_bits, uint64_t key_bits);
uint64_t jc2_jit_build_matrix(uint64_t* values, int total, uint32_t shapeIdx, const Chunk* chunk);
uint64_t jc2_jit_build_slice(uint64_t start_bits, uint64_t stop_bits, uint64_t step_bits);
uint64_t jc2_jit_build_class(uint32_t nameIdx, const Chunk* chunk, int isTrait);
uint64_t jc2_jit_get_global(uint32_t icIdx, const Chunk* chunk);
void jc2_jit_set_global(uint32_t icIdx, uint64_t val_bits, const Chunk* chunk);
uint64_t jc2_jit_get_ref_param(uint32_t bx);
void jc2_jit_set_ref_param(uint32_t bx, uint64_t val_bits);
uint64_t jc2_jit_build_namespace(uint64_t* values, uint32_t count, uint32_t nameIdx, const Chunk* chunk);
uint64_t jc2_jit_dict_init();
void jc2_jit_dict_append(uint64_t dict_bits, uint64_t key_bits, uint64_t val_bits);
uint64_t jc2_jit_concat_strings(uint64_t* values, uint32_t count);
uint64_t jc2_jit_format_string(uint64_t val_bits, uint32_t specIdx, const Chunk* chunk);
uint64_t jc2_jit_dict_rest(uint64_t obj_bits, uint64_t exclude_bits);
uint64_t jc2_jit_closure(uint64_t* values, uint32_t fnIdx, uint32_t registerOffset);
void jc2_jit_assign_global(uint32_t slot, uint64_t src_bits);

// Megamorphic Math Fallbacks (Step 89)
uint64_t jc2_jit_arith_add(uint64_t lhs_bits, uint64_t rhs_bits);
uint64_t jc2_jit_arith_sub(uint64_t lhs_bits, uint64_t rhs_bits);
uint64_t jc2_jit_arith_mul(uint64_t lhs_bits, uint64_t rhs_bits);
uint64_t jc2_jit_arith_div(uint64_t lhs_bits, uint64_t rhs_bits);
uint64_t jc2_jit_arith_idiv(uint64_t lhs_bits, uint64_t rhs_bits);
uint64_t jc2_jit_arith_mod(uint64_t lhs_bits, uint64_t rhs_bits);
uint64_t jc2_jit_arith_pow(uint64_t lhs_bits, uint64_t rhs_bits);
uint64_t jc2_jit_arith_ldiv(uint64_t lhs_bits, uint64_t rhs_bits);

// Megamorphic Bitwise & Unary Fallbacks (Step 90)
uint64_t jc2_jit_bitwise_and(uint64_t lhs_bits, uint64_t rhs_bits);
uint64_t jc2_jit_bitwise_or(uint64_t lhs_bits, uint64_t rhs_bits);
uint64_t jc2_jit_bitwise_xor(uint64_t lhs_bits, uint64_t rhs_bits);
uint64_t jc2_jit_bitwise_shl(uint64_t lhs_bits, uint64_t rhs_bits);
uint64_t jc2_jit_bitwise_shr(uint64_t lhs_bits, uint64_t rhs_bits);
uint64_t jc2_jit_unary_unm(uint64_t val_bits);
uint64_t jc2_jit_unary_bnot(uint64_t val_bits);

// Dynamic Properties & Indexing (Step 94)
uint64_t jc2_jit_get_prop(uint64_t obj_bits, uint32_t icIdx, const Chunk* chunk);
uint64_t jc2_jit_try_get_prop(uint64_t obj_bits, uint32_t icIdx, const Chunk* chunk);
void jc2_jit_set_prop(uint64_t obj_bits, uint64_t val_bits, uint32_t icIdx, const Chunk* chunk);
uint64_t jc2_jit_index_get(uint64_t* values, uint32_t dims, uint32_t noThrow);
uint64_t jc2_jit_index_set(uint64_t* values, uint32_t dims, uint32_t objReg);
uint64_t jc2_jit_in(uint64_t b_bits, uint64_t c_bits);
uint64_t jc2_jit_import(uint64_t b_bits);
uint64_t jc2_jit_match_type(uint64_t b_bits, uint64_t c_bits);
uint64_t jc2_jit_is_subset(uint64_t b_bits, uint64_t c_bits);
uint64_t jc2_jit_iter_init(uint64_t iterable_bits, uint32_t c);
uint64_t jc2_jit_iter_next(uint64_t state_bits);
uint64_t jc2_jit_is_uninit(uint64_t val_bits);
void jc2_jit_assert_param_type(uint64_t a_bits, uint32_t b, uint32_t c);
void jc2_jit_assert_type(uint64_t a_bits, uint64_t b_bits, uint32_t c);
uint64_t jc2_jit_truthy(uint64_t val_bits);
uint64_t jc2_jit_invoke(uint64_t* values, const JitInvokeInfo* info);
uint64_t jc2_jit_super_invoke(uint64_t* values, const JitSuperInvokeInfo* info);
uint64_t jc2_jit_get_super(uint64_t obj_bits, uint32_t nameIdx, const Chunk* chunk);
uint64_t jc2_jit_get_self();
uint64_t jc2_jit_get_current_closure();
uint64_t jc2_jit_get_upval(uint32_t uvIdx);
void jc2_jit_set_upval(uint32_t uvIdx, uint64_t val_bits);

// Megamorphic Comparison Fallbacks (Step 91)
uint64_t jc2_jit_cmp_eq(uint64_t lhs_bits, uint64_t rhs_bits);
uint64_t jc2_jit_cmp_neq(uint64_t lhs_bits, uint64_t rhs_bits);
uint64_t jc2_jit_cmp_lt(uint64_t lhs_bits, uint64_t rhs_bits);
uint64_t jc2_jit_cmp(uint64_t lhs_bits, uint64_t rhs_bits);
uint64_t jc2_jit_cmp_le(uint64_t lhs_bits, uint64_t rhs_bits);
uint64_t jc2_jit_cmp_gt(uint64_t lhs_bits, uint64_t rhs_bits);
uint64_t jc2_jit_cmp_ge(uint64_t lhs_bits, uint64_t rhs_bits);

// 全局变量（ref/const/delete）
void jc2_jit_set_global_ref(uint32_t icIdx, uint64_t val_bits, const Chunk* chunk);
void jc2_jit_define_const_global(uint32_t icIdx, uint64_t val_bits, const Chunk* chunk);
void jc2_jit_delete_global(uint32_t bx, const Chunk* chunk);
// 私有属性访问
uint64_t jc2_jit_get_private(uint64_t obj_bits, uint32_t icIdx, const Chunk* chunk);
void jc2_jit_set_private(uint64_t obj_bits, uint64_t val_bits, uint32_t icIdx, const Chunk* chunk);
void jc2_jit_define_private(uint64_t obj_bits, uint64_t val_bits, uint32_t icIdx, const Chunk* chunk);
void jc2_jit_define_private_const(uint64_t obj_bits, uint64_t val_bits, uint32_t icIdx, const Chunk* chunk);
void jc2_jit_define_prop(uint64_t obj_bits, uint64_t val_bits, uint32_t icIdx, const Chunk* chunk);
void jc2_jit_define_prop_const(uint64_t obj_bits, uint64_t val_bits, uint32_t icIdx, const Chunk* chunk);
void jc2_jit_method(uint64_t class_bits, uint64_t closure_bits, uint32_t nameIdx, const Chunk* chunk, int kind);
void jc2_jit_inherit(uint64_t sub_bits, uint64_t super_bits);
void jc2_jit_with_trait(uint64_t cls_bits, uint64_t trait_bits);
void jc2_jit_freeze_class(uint64_t cls_bits);
// 容器构建与操作
uint64_t jc2_jit_list_init();
void jc2_jit_list_append(uint64_t list_bits, uint64_t val_bits);
uint64_t jc2_jit_set_init();
void jc2_jit_set_append(uint64_t set_bits, uint64_t val_bits);
uint64_t jc2_jit_matrix_comp_init();
void jc2_jit_matrix_comp_append(uint64_t acc_bits, uint64_t elem_bits);
uint64_t jc2_jit_matrix_comp_end(uint64_t acc_bits);
uint64_t jc2_jit_make_spread(uint64_t val_bits, uint32_t isKeyword);
uint64_t jc2_jit_stringify(uint64_t val_bits);
// 断言与匹配
void jc2_jit_assert_return_type(uint64_t a_bits);
uint64_t jc2_jit_match_shape(uint64_t b_bits, uint32_t shapeIdx, const Chunk* chunk);
uint64_t jc2_jit_match_init(uint64_t b_bits);

} // namespace jc

#endif // JC2_VM_H

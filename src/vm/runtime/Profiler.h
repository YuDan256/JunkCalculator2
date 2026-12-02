#ifndef JC2_PROFILER_H
#define JC2_PROFILER_H

#include <chrono>
#include <cstdint>
#include <map>
#include <string>
#include <unordered_map>
#include <utility>

namespace jc {

struct CallFrame;
struct CompiledFunction;
struct TaskState;

class Profiler {
public:
    struct Record {
        int callCount = 0;
        double totalTimeMs = 0.0;
        double selfTimeMs = 0.0;
        uint64_t instructionCount = 0;
    };

    struct InstSite {
        const CompiledFunction* function = nullptr;
        int pc = 0;
        uint64_t count = 0;
    };

    void beginRun();
    void addParseCompile(double ms);

    void frameStart(CallFrame* frame);
    void frameEnd(CallFrame* frame, const CallFrame* taskRootFrame, const std::string& taskName);
    void pauseTaskFrames(CallFrame* frames, int frameCount, int taskRootDepth);
    void resumeTaskFrames(CallFrame* frames, int frameCount, int taskRootDepth);
    void droppedTaskFrames(TaskState* state);
    void onInstruction(const CompiledFunction* function, int pc);

    void taskCreated() { ++taskCreated_; }
    void taskDone() { ++taskDone_; }
    void taskCancelled() { ++taskCancelled_; }
    void taskFailed() { ++taskFailed_; }
    void taskYield() { ++taskYields_; }
    void taskResume() { ++taskResumes_; }
    void taskJoin() { ++taskJoins_; }
    void taskSwitch() { ++taskSwitches_; }
    void addSnapshotTime(double ms) { taskSnapshotMs_ += ms; }
    void addTaskDriver(double ms) { taskDriverMs_ += ms; }
    void addRunLoop(double ms) { runLoopMs_ += ms; }
    void addRestoreTime(double ms) { taskRestoreMs_ += ms; }

    void print() const;
    void clear();

private:
    std::unordered_map<std::string, Record> data_;
    std::map<std::pair<const CompiledFunction*, int>, InstSite> instructionSites_;
    uint64_t instructionTotal_ = 0;
    double parseCompileMs_ = 0.0;
    uint64_t taskCreated_ = 0;
    uint64_t taskDone_ = 0;
    uint64_t taskCancelled_ = 0;
    uint64_t taskFailed_ = 0;
    uint64_t taskYields_ = 0;
    uint64_t taskResumes_ = 0;
    uint64_t taskJoins_ = 0;
    uint64_t taskSwitches_ = 0;
    double taskSnapshotMs_ = 0.0;
    double taskDriverMs_ = 0.0;
    double runLoopMs_ = 0.0;
    double taskRestoreMs_ = 0.0;
    std::chrono::time_point<std::chrono::steady_clock> wallStart_;
    bool wallStarted_ = false;
};

} // namespace jc

#endif // JC2_PROFILER_H

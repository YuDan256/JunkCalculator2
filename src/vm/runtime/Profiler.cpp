#include "vm/runtime/Profiler.h"
#include "vm/VM.h"
#include "frontend/Highlight.h"

#include <algorithm>
#include <iomanip>
#include <sstream>

extern bool g_profile;

namespace jc {

void Profiler::beginRun() {
    if (!g_profile) return;
    wallStart_ = std::chrono::steady_clock::now();
    wallStarted_ = true;
    parseCompileMs_ = 0.0;
    instructionSites_.clear();
    instructionTotal_ = 0;
    taskCreated_ = taskDone_ = taskCancelled_ = taskFailed_ = 0;
    taskYields_ = taskResumes_ = taskJoins_ = taskSwitches_ = 0;
    taskSnapshotMs_ = taskRestoreMs_ = taskDriverMs_ = 0.0;
    runLoopMs_ = 0.0;
    GcHeap::get().resetGcTime();
}

void Profiler::addParseCompile(double ms) {
    if (g_profile) parseCompileMs_ += ms;
}

void Profiler::frameStart(CallFrame* frame) {
    if (!g_profile || !frame) return;
    frame->startTime = std::chrono::steady_clock::now();
    frame->childTimeMs = 0.0;
    frame->instructionCount = 0;
    frame->profileAccumMs = 0.0;
}

void Profiler::frameEnd(CallFrame* frame, const CallFrame* taskRootFrame, const std::string& taskName) {
    if (!g_profile || !frame) return;
    auto endTime = std::chrono::steady_clock::now();
    double elapsed = frame->profileAccumMs +
        std::chrono::duration<double, std::milli>(endTime - frame->startTime).count();
    frame->profileAccumMs = 0.0;
    std::string fnName = frame->function ? frame->function->name : "<unknown>";
    if (!taskName.empty()) fnName = taskName;
    auto& record = data_[fnName];
    record.callCount++;
    record.totalTimeMs += elapsed;
    record.selfTimeMs += (elapsed - frame->childTimeMs);
    record.instructionCount += frame->instructionCount;
    if (taskRootFrame && frame > taskRootFrame) {
        (frame - 1)->childTimeMs += elapsed;
    }
}

void Profiler::pauseTaskFrames(CallFrame* frames, int frameCount, int taskRootDepth) {
    if (!g_profile) return;
    auto now = std::chrono::steady_clock::now();
    for (int i = taskRootDepth; i < frameCount; ++i) {
        CallFrame& frame = frames[i];
        if (!frame.function) continue;
        frame.profileAccumMs += std::chrono::duration<double, std::milli>(now - frame.startTime).count();
        frame.startTime = now;
    }
}

void Profiler::resumeTaskFrames(CallFrame* frames, int frameCount, int taskRootDepth) {
    if (!g_profile) return;
    auto now = std::chrono::steady_clock::now();
    for (int i = taskRootDepth; i < frameCount; ++i) {
        frames[i].startTime = now;
    }
}

void Profiler::droppedTaskFrames(TaskState* state) {
    if (!g_profile || !state || state->frames.empty()) return;
    auto& snapshots = state->frames;
    for (size_t i = 1; i < snapshots.size(); ++i) {
        if (snapshots[i].function) {
            snapshots[i - 1].childTimeMs += snapshots[i].profileAccumMs;
        }
    }
    for (size_t i = 0; i < snapshots.size(); ++i) {
        auto& snap = snapshots[i];
        if (!snap.function) continue;
        std::string fnName = snap.function->name;
        if (i == 0 && !state->name.empty()) fnName = state->name;
        double elapsed = snap.profileAccumMs;
        auto& record = data_[fnName];
        record.callCount++;
        record.totalTimeMs += elapsed;
        record.selfTimeMs += elapsed - snap.childTimeMs;
        record.instructionCount += snap.instructionCount;
    }
}

void Profiler::onInstruction(const CompiledFunction* function, int pc) {
    if (!g_profile) return;
    ++instructionTotal_;
    auto& site = instructionSites_[{function, pc}];
    site.function = function;
    site.pc = pc;
    ++site.count;
}

void Profiler::clear() {
    data_.clear();
    instructionSites_.clear();
    instructionTotal_ = 0;
    parseCompileMs_ = 0.0;
    taskCreated_ = taskDone_ = taskCancelled_ = taskFailed_ = 0;
    taskYields_ = taskResumes_ = taskJoins_ = taskSwitches_ = 0;
    taskSnapshotMs_ = taskRestoreMs_ = taskDriverMs_ = 0.0;
    runLoopMs_ = 0.0;
    GcHeap::get().resetGcTime();
    wallStarted_ = false;
}

void Profiler::print() const {
    if (!g_profile || (data_.empty() && !wallStarted_)) return;

    auto paint = [](const std::string& s, const char* color) {
        return jc::col(color) + s + jc::col(jc::Ansi::RESET);
    };
    auto padRight = [](std::string s, size_t width) {
        if (s.size() < width) s.append(width - s.size(), ' ');
        return s;
    };
    auto padLeft = [](std::string s, size_t width) {
        if (s.size() < width) s.insert(0, width - s.size(), ' ');
        return s;
    };
    auto leftCell = [&](std::string s, size_t width, const char* color) {
        return paint(padRight(std::move(s), width), color);
    };
    auto rightCell = [&](std::string s, size_t width, const char* color) {
        return paint(padLeft(std::move(s), width), color);
    };
    auto formatMs = [](double ms) {
        std::ostringstream os;
        os << std::fixed << std::setprecision(3) << ms << " ms";
        return os.str();
    };
    auto formatCount = [](uint64_t n) {
        std::string s = std::to_string(n);
        for (int i = static_cast<int>(s.size()) - 3; i > 0; i -= 3) s.insert(i, ",");
        return s;
    };
    auto formatPc = [](int pc) {
        std::ostringstream os;
        os << std::setw(3) << std::setfill('0') << pc;
        return os.str();
    };
    auto truncateName = [](std::string s, size_t width) {
        if (s.size() <= width) return s;
        size_t left = (width > 3) ? (width - 3) / 2 : 0;
        size_t right = (width > 3) ? width - 3 - left : 0;
        return s.substr(0, left) + "..." + s.substr(s.size() - right);
    };

    double wallMs = 0.0;
    if (wallStarted_) {
        wallMs = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - wallStart_).count();
    }
    double parseMs = parseCompileMs_;
    double vmRunMs = std::max(0.0, wallMs - parseMs);
    double vmCodeMs = 0.0;
    for (const auto& [name, record] : data_) {
        vmCodeMs += std::max(0.0, record.selfTimeMs);
    }
    double outsideMs = std::max(0.0, vmRunMs - vmCodeMs);
    double taskSwitchMs = taskSnapshotMs_ + taskRestoreMs_;
    double taskUnwindMs = std::max(0.0, runLoopMs_ - vmCodeMs - taskSwitchMs);
    double otherMs = std::max(0.0, outsideMs - taskSwitchMs - taskDriverMs_ - taskUnwindMs);
    auto share = [](double part, double total) -> double {
        return total > 0.0 ? part * 100.0 / total : 0.0;
    };

    std::cout << "\n" << paint("JC2 Profiler", jc::Ansi::BRIGHT_CYAN) << "\n";

    auto metric = [&](const std::string& label, double ms, const char* labelColor,
                      const std::string& note = "") {
        std::ostringstream pct;
        pct << std::fixed << std::setprecision(1) << share(ms, wallMs) << "%";
        std::cout << "  " << leftCell(label, 20, labelColor)
                  << rightCell(formatMs(ms), 13, jc::Ansi::WHITE)
                  << rightCell(pct.str(), 8, jc::Ansi::CYAN);
        if (!note.empty()) std::cout << "   " << paint(note, jc::Ansi::GRAY);
        std::cout << "\n";
    };

    metric("Wall time", wallMs, jc::Ansi::WHITE);
    metric("Parse/compile", parseMs, jc::Ansi::GRAY);
    metric("VM run", vmRunMs, jc::Ansi::GRAY);
    metric("VM code", vmCodeMs, jc::Ansi::GRAY, "sum of self");
    metric("Outside VM code", outsideMs,
        outsideMs > vmRunMs * 0.5 ? jc::Ansi::YELLOW : jc::Ansi::GRAY,
        "VM run - VM code");
    metric("Task switch", taskSwitchMs,
        taskSwitchMs > 1.0 ? jc::Ansi::YELLOW : jc::Ansi::GRAY,
        "snapshot + restore");
    metric("Task unwind", taskUnwindMs,
        taskUnwindMs > vmRunMs * 0.2 ? jc::Ansi::YELLOW : jc::Ansi::GRAY,
        "estimated signal unwind");
    metric("Task driver", taskDriverMs_,
        taskDriverMs_ > vmRunMs * 0.2 ? jc::Ansi::YELLOW : jc::Ansi::GRAY,
        "outside task slices");
    metric("GC total", GcHeap::get().gcTimeMs(),
        GcHeap::get().gcTimeMs() > vmRunMs * 0.2 ? jc::Ansi::YELLOW : jc::Ansi::GRAY,
        "may overlap VM code");
    metric("Other VM overhead", otherMs,
        otherMs > vmRunMs * 0.2 ? jc::Ansi::YELLOW : jc::Ansi::GRAY,
        "residual outside");

    std::cout << "\n" << paint("Tasks", jc::Ansi::BRIGHT_CYAN) << "\n";
    std::cout << "  created " << paint(formatCount(taskCreated_), jc::Ansi::WHITE)
              << "    done " << paint(formatCount(taskDone_), jc::Ansi::WHITE)
              << "    cancelled " << paint(formatCount(taskCancelled_), jc::Ansi::WHITE)
              << "    failed " << paint(formatCount(taskFailed_), jc::Ansi::WHITE) << "\n";
    std::cout << "  yields " << paint(formatCount(taskYields_), jc::Ansi::WHITE)
              << "   resumes " << paint(formatCount(taskResumes_), jc::Ansi::WHITE)
              << "   joins " << paint(formatCount(taskJoins_), jc::Ansi::WHITE)
              << "   switches " << paint(formatCount(taskSwitches_), jc::Ansi::WHITE) << "\n";
    std::cout << "  switch cost " << paint(formatMs(taskSnapshotMs_ + taskRestoreMs_), jc::Ansi::WHITE)
              << "   snapshot " << paint(formatMs(taskSnapshotMs_), jc::Ansi::WHITE)
              << "   restore " << paint(formatMs(taskRestoreMs_), jc::Ansi::WHITE) << "\n";

    std::vector<std::pair<std::string, Record>> sortedData(data_.begin(), data_.end());
    std::sort(sortedData.begin(), sortedData.end(), [](const auto& a, const auto& b) {
        return a.second.selfTimeMs > b.second.selfTimeMs;
    });

    std::cout << "\n" << paint("Hot functions", jc::Ansi::BRIGHT_CYAN)
              << "                                    " << paint("sorted by self", jc::Ansi::GRAY) << "\n\n";
    std::cout << "  " << leftCell("#", 3, jc::Ansi::GRAY)
              << "  " << leftCell("Function", 26, jc::Ansi::GRAY)
              << rightCell("Calls", 9, jc::Ansi::GRAY)
              << rightCell("Insts", 11, jc::Ansi::GRAY)
              << rightCell("Total", 12, jc::Ansi::GRAY)
              << rightCell("Self", 12, jc::Ansi::GRAY)
              << rightCell("Self%", 8, jc::Ansi::GRAY) << "\n";
    std::cout << paint(std::string(85, '-'), jc::Ansi::BLUE) << "\n";

    const size_t maxFunctions = 20;
    for (size_t i = 0; i < sortedData.size() && i < maxFunctions; ++i) {
        const auto& [name, record] = sortedData[i];
        std::string display = truncateName(name, 24);
        std::ostringstream selfPct;
        selfPct << std::fixed << std::setprecision(1) << share(record.selfTimeMs, vmCodeMs) << "%";
        const char* nameColor = i < 3 ? jc::Ansi::BRIGHT_YELLOW : jc::Ansi::WHITE;
        std::cout << "  " << rightCell(std::to_string(i + 1), 3, jc::Ansi::GRAY)
                  << "  " << leftCell(display, 26, nameColor)
                  << rightCell(std::to_string(record.callCount), 9, jc::Ansi::GRAY)
                  << rightCell(formatCount(record.instructionCount), 11, jc::Ansi::GRAY)
                  << rightCell(formatMs(record.totalTimeMs), 12, jc::Ansi::WHITE)
                  << rightCell(formatMs(record.selfTimeMs), 12, jc::Ansi::WHITE)
                  << rightCell(selfPct.str(), 8, jc::Ansi::CYAN) << "\n";
    }
    if (sortedData.size() > maxFunctions) {
        std::cout << "  " << paint("... " + std::to_string(sortedData.size() - maxFunctions) +
            " more functions", jc::Ansi::GRAY) << "\n";
    }

    if (!instructionSites_.empty()) {
        std::vector<InstSite> sites;
        sites.reserve(instructionSites_.size());
        for (const auto& [key, site] : instructionSites_) sites.push_back(site);
        std::sort(sites.begin(), sites.end(), [](const auto& a, const auto& b) {
            return a.count > b.count;
        });

        std::cout << "\n" << paint("Hot instructions", jc::Ansi::BRIGHT_CYAN)
                  << "                              " << paint("top 10 by execution count", jc::Ansi::GRAY) << "\n\n";
        std::cout << "  " << leftCell("#", 3, jc::Ansi::GRAY)
                  << "  " << leftCell("Function", 26, jc::Ansi::GRAY)
                  << rightCell("PC", 6, jc::Ansi::GRAY) << " "
                  << leftCell("Opcode", 12, jc::Ansi::GRAY)
                  << rightCell("Count", 11, jc::Ansi::GRAY)
                  << rightCell("Share", 8, jc::Ansi::GRAY) << "\n";
        std::cout << paint(std::string(71, '-'), jc::Ansi::BLUE) << "\n";

        const size_t maxSites = 10;
        for (size_t i = 0; i < sites.size() && i < maxSites; ++i) {
            const auto& site = sites[i];
            if (!site.function || site.pc < 0 ||
                site.pc >= static_cast<int>(site.function->chunk.code.size())) continue;
            std::string display = truncateName(site.function->name, 24);
            std::ostringstream pct;
            pct << std::fixed << std::setprecision(1)
                << share(static_cast<double>(site.count), static_cast<double>(instructionTotal_)) << "%";
            OpCode op = static_cast<OpCode>(site.function->chunk.code[site.pc] & 0xFF);
            const char* nameColor = i < 3 ? jc::Ansi::BRIGHT_YELLOW : jc::Ansi::WHITE;
            std::cout << "  " << rightCell(std::to_string(i + 1), 3, jc::Ansi::GRAY)
                      << "  " << leftCell(display, 26, nameColor)
                      << rightCell(formatPc(site.pc), 6, jc::Ansi::GRAY) << " "
                      << leftCell(opCodeToString(op), 12, jc::Ansi::CYAN)
                      << rightCell(formatCount(site.count), 11, jc::Ansi::WHITE)
                      << rightCell(pct.str(), 8, jc::Ansi::CYAN) << "\n";
        }
        if (sites.size() > maxSites) {
            std::cout << "  " << paint("... " + std::to_string(sites.size() - maxSites) +
                " more instruction sites", jc::Ansi::GRAY) << "\n";
        }
    }

    std::cout << "\n" << paint(std::to_string(data_.size()) + " functions     " +
        formatCount(instructionTotal_) + " insts     " +
        formatMs(wallMs) + " wall     " + formatMs(vmCodeMs) + " VM code", jc::Ansi::GRAY) << "\n";
}

void VM::profileFrameEnd(CallFrame* frame) {
    const CallFrame* rootFrame = (taskRootDepth >= 0 && taskRootDepth < frameCount)
        ? &frames[taskRootDepth] : nullptr;
    std::string taskName;
    if (rootFrame && frame == rootFrame && runningTask) {
        auto* state = static_cast<TaskState*>(runningTask->state);
        if (state) taskName = state->name;
    }
    profiler.frameEnd(frame, rootFrame, taskName);
}

void VM::profilePauseTaskFrames() {
    profiler.pauseTaskFrames(frames, frameCount, taskRootDepth);
}

void VM::profileResumeTaskFrames() {
    profiler.resumeTaskFrames(frames, frameCount, taskRootDepth);
}

void VM::profileDroppedTaskFrames(TaskState* state) {
    profiler.droppedTaskFrames(state);
}

} // namespace jc

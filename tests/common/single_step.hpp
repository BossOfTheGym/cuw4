#pragma once

#include <csignal>

#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include "cuw4/base/typedefs.hpp"

// Kills a process at an exact point: a forked child runs the job one instruction at a time.

// Is it possible at all. Does not call fork handlers, so it may be used by tests that must not touch cuw4.
inline bool can_trace_children() {
    pid_t child = (pid_t)syscall(SYS_clone, SIGCHLD, nullptr, nullptr, nullptr, nullptr);
    if (child == 0) {
        _exit(ptrace(PTRACE_TRACEME, 0, nullptr, nullptr) == 0 ? 0 : 1);
    }
    int status = 0;
    return child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

enum class StepResult { Killed, Finished, NotPermitted, Failed };

// Executes at most max_steps instructions of the job and kills the child with SIGKILL. A system call is one instruction.
// num_steps is the number of executed instructions, it includes a few that surround the job.
// after_step() is called in the parent while the child is stopped after an instruction, it may look at shared memory
// and change max_steps.
template<class Job, class AfterStep>
StepResult run_steps(Job&& job, const cuw4::uint64& max_steps, cuw4::uint64& num_steps, AfterStep&& after_step) {
    num_steps = 0;
    pid_t child = fork();
    if (child == 0) {
        if (ptrace(PTRACE_TRACEME, 0, nullptr, nullptr) != 0) {
            _exit(2);
        }
        raise(SIGSTOP);
        _exit(job() ? 0 : 1);
    }
    int status = 0;
    if (child < 0 || waitpid(child, &status, 0) != child) {
        return StepResult::Failed;
    }
    if (WIFEXITED(status)) {
        return StepResult::NotPermitted;
    }
    while (WIFSTOPPED(status) && num_steps < max_steps) {
        // the first stop and those after the steps, anything else is an error of the job
        if (WSTOPSIG(status) != SIGSTOP && WSTOPSIG(status) != SIGTRAP) {
            break;
        }
        ptrace(PTRACE_SINGLESTEP, child, nullptr, nullptr);
        waitpid(child, &status, 0);
        num_steps++;
        after_step();
    }
    if (WIFEXITED(status)) {
        return WEXITSTATUS(status) == 0 ? StepResult::Finished : StepResult::Failed;
    }
    bool stepped = WIFSTOPPED(status) && (WSTOPSIG(status) == SIGTRAP || WSTOPSIG(status) == SIGSTOP);
    kill(child, SIGKILL);
    waitpid(child, &status, 0);
    return stepped ? StepResult::Killed : StepResult::Failed;
}

template<class Job>
StepResult run_steps(Job&& job, cuw4::uint64 max_steps, cuw4::uint64& num_steps) {
    return run_steps(job, max_steps, num_steps, [] {});
}

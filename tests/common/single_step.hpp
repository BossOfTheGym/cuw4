#pragma once

#include <csignal>

#include <sys/ptrace.h>
#include <sys/wait.h>
#include <unistd.h>

#include "cuw4/base/typedefs.hpp"

// Kills a process at an exact point: a forked child runs the job one instruction at a time.
enum class StepResult { Killed, Finished, NotPermitted, Failed };

// Executes at most max_steps instructions of the job and kills the child with SIGKILL. A system call is one instruction.
// num_steps is the number of executed instructions, it includes a few that surround the job.
template<class Job>
StepResult run_steps(Job&& job, cuw4::uint64 max_steps, cuw4::uint64& num_steps) {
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
    }
    if (WIFEXITED(status)) {
        return WEXITSTATUS(status) == 0 ? StepResult::Finished : StepResult::Failed;
    }
    bool stepped = WIFSTOPPED(status) && (WSTOPSIG(status) == SIGTRAP || WSTOPSIG(status) == SIGSTOP);
    kill(child, SIGKILL);
    waitpid(child, &status, 0);
    return stepped ? StepResult::Killed : StepResult::Failed;
}

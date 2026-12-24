#pragma once

#include <sys/wait.h>
#include <unistd.h>

// Starts a forked child that runs the job, which returns true on success. gtest macros do not work in the child.
template<class Job>
pid_t start_child(Job&& job) {
    pid_t child = fork();
    if (child == 0) {
        _exit(job() ? 0 : 1);
    }
    return child;
}

// Returns true if the child has exited normally and its job has succeeded.
inline bool wait_child(pid_t child) {
    int status = 0;
    return child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

template<class Job>
bool run_child(Job&& job) {
    return wait_child(start_child(job));
}

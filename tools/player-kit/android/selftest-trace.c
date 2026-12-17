// The self-test APK's tracer (CI's x86_64 emulator check only, never in the release APK).
// zig's static x86_64 Linux executable makes x86_64's older system calls (access, open,
// stat...), which Android's filter for apps refuses there; arm64, a phone's, has only the
// newer ones (faccessat, openat, newfstatat...). The tracer runs the program as its
// debugger and makes each such call again as its newer one, so the emulator checks the
// rest of the build. A call it doesn't know is named in the log, and the program ends as
// the filter would end it (status 159).
#include <signal.h>
#include <stdio.h>
#include <sys/ptrace.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <unistd.h>

enum { AT_CWD = -100, NOFOLLOW = 0x100, REMOVEDIR = 0x200 };

// The newer call in place of an older one, its arguments moved; false: not one of them.
static int translate(struct user_regs_struct* r) {
    const unsigned long a = r->rdi, b = r->rsi, c = r->rdx;
    const unsigned long cwd = (unsigned long)(long)AT_CWD;
    switch (r->orig_rax) {
    case 2: r->rax = 257, r->rdi = cwd, r->rsi = a, r->rdx = b, r->r10 = c; return 1;  // open: openat
    case 4: r->rax = 262, r->rdi = cwd, r->rsi = a, r->rdx = b, r->r10 = 0; return 1;  // stat: newfstatat
    case 6: r->rax = 262, r->rdi = cwd, r->rsi = a, r->rdx = b, r->r10 = NOFOLLOW; return 1;  // lstat
    case 21: r->rax = 269, r->rdi = cwd, r->rsi = a, r->rdx = b, r->r10 = 0; return 1;  // access: faccessat
    case 22: r->rax = 293, r->rdi = a, r->rsi = 0; return 1;  // pipe: pipe2
    case 82: r->rax = 264, r->rdi = cwd, r->rsi = a, r->rdx = cwd, r->r10 = b; return 1;  // rename: renameat
    case 83: r->rax = 258, r->rdi = cwd, r->rsi = a, r->rdx = b; return 1;  // mkdir: mkdirat
    case 84: r->rax = 263, r->rdi = cwd, r->rsi = a, r->rdx = REMOVEDIR; return 1;  // rmdir: unlinkat
    case 85: r->rax = 257, r->rdi = cwd, r->rsi = a, r->rdx = 01101, r->r10 = b; return 1;  // creat: openat
    case 86: r->rax = 265, r->rdi = cwd, r->rsi = a, r->rdx = cwd, r->r10 = b, r->r8 = 0; return 1;  // link: linkat
    case 87: r->rax = 263, r->rdi = cwd, r->rsi = a, r->rdx = 0; return 1;  // unlink: unlinkat
    case 88: r->rax = 266, r->rdi = a, r->rsi = cwd, r->rdx = b; return 1;  // symlink: symlinkat
    case 89: r->rax = 267, r->rdi = cwd, r->rsi = a, r->rdx = b, r->r10 = c; return 1;  // readlink: readlinkat
    case 90: r->rax = 268, r->rdi = cwd, r->rsi = a, r->rdx = b; return 1;  // chmod: fchmodat
    case 213: r->rax = 291, r->rdi = 0; return 1;  // epoll_create: epoll_create1
    default: return 0;
    }
}

int main(int argc, char** argv) {
    if (argc < 2) return 2;
    const pid_t child = fork();
    if (child < 0) { perror("qilin_trace: fork"); return 2; }
    if (child == 0) {
        ptrace(PTRACE_TRACEME, 0, 0, 0);
        raise(SIGSTOP);
        execv(argv[1], argv + 1);
        perror("qilin_trace: exec");
        _exit(127);
    }
    int status = 0;
    if (waitpid(child, &status, 0) < 0) { perror("qilin_trace: wait"); return 2; }
    if (ptrace(PTRACE_SETOPTIONS, child, 0, PTRACE_O_EXITKILL | PTRACE_O_TRACECLONE | PTRACE_O_TRACEFORK |
               PTRACE_O_TRACEVFORK | PTRACE_O_TRACEEXEC) != 0)
        perror("qilin_trace: options");
    ptrace(PTRACE_CONT, child, 0, 0);
    unsigned long long seen[8] = {0};  // the calls translated, each named once
    for (;;) {
        const pid_t who = waitpid(-1, &status, __WALL);
        if (who < 0) return 2;
        if (WIFEXITED(status) || WIFSIGNALED(status)) {
            if (who != child) continue;
            return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
        }
        if (!WIFSTOPPED(status)) continue;
        int signal = WSTOPSIG(status);
        if (status >> 16 || signal == SIGTRAP || signal == SIGSTOP) signal = 0;  // ptrace's own stops
        else if (signal == SIGSYS) {
            siginfo_t info;
            struct user_regs_struct regs;
            if (ptrace(PTRACE_GETSIGINFO, who, 0, &info) == 0 && ptrace(PTRACE_GETREGS, who, 0, &regs) == 0) {
                const unsigned long call = regs.orig_rax = (unsigned long)info.si_syscall;
                if (translate(&regs)) {
                    regs.orig_rax = regs.rax;
                    regs.rip -= 2;  // the syscall instruction again, now the newer call
                    if (ptrace(PTRACE_SETREGS, who, 0, &regs) == 0) {
                        if (call < 512 && !(seen[call / 64] & 1ull << call % 64)) {
                            seen[call / 64] |= 1ull << call % 64;
                            fprintf(stderr, "qilin_trace: system call %lu made as %lu\n", call, (unsigned long)regs.rax);
                        }
                        signal = 0;
                    }
                } else {
                    fprintf(stderr, "qilin_trace: the system call filter refused call %lu in %d\n", call, (int)who);
                }
            }
        }
        ptrace(PTRACE_CONT, who, 0, (void*)(long)signal);
    }
}

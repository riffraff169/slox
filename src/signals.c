#include <time.h>
#include <signal.h>
#include <stdio.h>
#include <stdbool.h>
#include <errno.h>

#include "vm.h"
#include "native.h"
#include "signals.h"
#include "value.h"
#include "memory.h"
#include "debug.h"

volatile sig_atomic_t pending_signals[MAX_SIGNALS] = {0};
Value signal_callbacks[MAX_SIGNALS];

#ifdef USE_SIGNALFD
#include <sys/signalfd.h>


int setup_signal_fd() {
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);

    sigprocmask(SIG_BLOCK, &mask, NULL);

    int sfd = signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
    return sfd;
}
#endif

static void c_signal_handler(int sig) {
    if (sig > 0 && sig < MAX_SIGNALS) {
        pending_signals[sig] = 1;
    }
}

//@ Signal
//: trap
// Requires:
//   Number: signum
//   Callback: callback
// Returns:
//   Nil
Value lox_signal_trap(int argCount, Value* args) {
    if (argCount < 2 || !IS_NUMERIC(args[0]) || !isCallable(args[1])) {
        runtimeError("trap() expects a signal number and a callback function.");
        return NIL_VAL;
    }

    int sig = (int)AS_NUMERIC(args[0]);
    Value callback = args[1];

    if (sig <= 0 || sig >= MAX_SIGNALS) {
        // error
        return NIL_VAL;
    }

    signal_callbacks[sig] = callback;

    // register host signal handler
    struct sigaction sa;
    sa.sa_handler = c_signal_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    sigaction(sig, &sa, NULL);

    return NIL_VAL;
}

bool has_pending_signals(void) {
    for (int i = 1; i < MAX_SIGNALS; i++) {
        if (pending_signals[i]) return true;
    }
    return false;
}

static void unwindCallbackFrames(int priorFrameCount);

// Run a signal callback to completion, then restore the VM stack. This is the
// same contract as a timer callback, so signal handlers can be dispatched from
// inside a blocking native function (not just from the run loop).
static void runSignalCallback(Value callback, int sig) {
    int oldExitDepth = vm.nativeExitDepth;
    Value* callbackStackStart = vm.stackTop;
    int priorFrameCount = vm.frameCount;
    int priorTryCount = vm.tryCount;

    vm.nativeExitDepth = vm.frameCount;

    push(callback);
    push(INT_VAL(sig));
    if (callValue(callback, 1)) {
        if (vm.frameCount > priorFrameCount) {
            CallFrame* frame = &vm.frames[vm.frameCount - 1];
            frame->isTimer = true;
            InterpretResult result = run();

            if (result == INTERPRET_RUNTIME_ERROR) {
                unwindCallbackFrames(priorFrameCount);
            }
        }
    }

    if (vm.tryCount < priorTryCount) {
        // The callback's exception was handled by an outer try block. Its
        // stack has already been unwound to the catch target, so leave it.
        vm.nativeExitDepth = oldExitDepth;
        return;
    }

    if (vm.tryCount > priorTryCount) {
        vm.tryCount = priorTryCount;
    }

    vm.stackTop = callbackStackStart;
    vm.nativeExitDepth = oldExitDepth;
}

void process_pending_signals() {
    for (int sig = 1; sig < MAX_SIGNALS; sig++) {
        if (pending_signals[sig]) {
            pending_signals[sig] = 0;

            Value cb = signal_callbacks[sig];
            if (!IS_NIL(cb)) {
                runSignalCallback(cb, sig);
            }
        }
    }
}

TimerManager timerMgr = { .nextId = 1 };

uint64_t getCurrentTimeMs(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)(ts.tv_nsec / 1000000);
}

//@ Timer
//: _start
// Start timer
// Requires:
//   Number: delayMs
//   Number: intervalMs
//   Value: callback
// Returns:
//   Number: id
Value timerStartNative(int argCount, Value* args) {
    if (argCount < 3 || !IS_NUMERIC(args[0]) || !IS_NUMERIC(args[1]) ||
            !isCallable(args[2])) {
        return INT_VAL(-1);
    }

    double delayMs = AS_NUMERIC(args[0]);
    double intervalMs = AS_NUMERIC(args[1]);
    Value callback = args[2];

    if (delayMs < 0) delayMs = 0;

    int slot = -1;
    for (int i = 0; i < MAX_TIMERS; i++) {
        if (!timerMgr.entries[i].active && !timerMgr.entries[i].running) {
            slot = i;
            break;
        }
    }

    if (slot == -1) {
        return INT_VAL(-1);
    }

    int id = timerMgr.nextId++;
    uint64_t now = getCurrentTimeMs();

    timerMgr.entries[slot].id = id;
    timerMgr.entries[slot].fireAtMs = now + (uint64_t)delayMs;
    timerMgr.entries[slot].intervalMs = (intervalMs > 0) ? (uint64_t)intervalMs : 0;
    timerMgr.entries[slot].callback = callback;
    timerMgr.entries[slot].active = true;
    timerMgr.entries[slot].running = false;

    return INT_VAL(id);
}

//@ Timer
//: _stop
// Stop timer
// Requires:
//   Number: handle
// Returns:
//   Bool: Successful or not
Value timerStopNative(int argCount, Value* args) {
    if (argCount < 1) {
        return BOOL_VAL(false);
    }

    Value handleVal = IS_INT(args[0]) ? args[0] : ((argCount > 1 && IS_INT(args[1])) ? args[1] : NIL_VAL);

    if (!IS_INT(handleVal)) {
        return BOOL_VAL(false);
    }

    int handle = (int)AS_INT(handleVal);
    for (int i = 0; i < MAX_TIMERS; i++) {
        if ((timerMgr.entries[i].active || timerMgr.entries[i].running) &&
                timerMgr.entries[i].id == handle) {
            timerMgr.entries[i].active = false;
            return BOOL_VAL(true);
        }
    }

    return BOOL_VAL(false);
}

//@ Timer
//: _stopAll
// Stop all timers
Value timerStopAllNative(int argCount, Value* args) {
    for (int i = 0; i < MAX_TIMERS; i++) {
        timerMgr.entries[i].active = false;
    }
    return NIL_VAL;
}

static void unwindCallbackFrames(int priorFrameCount) {
    while (vm.frameCount > priorFrameCount) {
        CallFrame* frame = &vm.frames[vm.frameCount - 1];

        while (frame->deferHooks.count > 0) {
            Value deferVal = frame->deferHooks.values[--frame->deferHooks.count];
            vmCall(AS_CLOSURE(deferVal), 0);
        }
        freeValueArray(&frame->deferHooks);
        vm.frameCount--;
    }
}

static void runTimerCallback(Value callback) {
    int oldExitDepth = vm.nativeExitDepth;
    Value* callbackStackStart = vm.stackTop;
    int priorFrameCount = vm.frameCount;
    int priorTryCount = vm.tryCount;

    vm.nativeExitDepth = vm.frameCount;

    push(callback);
    if (callValue(callback, 0)) {
        if (vm.frameCount > priorFrameCount) {
            CallFrame* frame = &vm.frames[vm.frameCount - 1];
            frame->isTimer = true;
            InterpretResult result = run();

            if (result == INTERPRET_RUNTIME_ERROR) {
                unwindCallbackFrames(priorFrameCount);
            }
        }
    }

    if (vm.tryCount < priorTryCount) {
        // The callback's exception was handled by an outer try block. Its
        // stack has already been unwound to the catch target, so leave it.
        vm.nativeExitDepth = oldExitDepth;
        return;
    }

    if (vm.tryCount > priorTryCount) {
        vm.tryCount = priorTryCount;
    }

    vm.stackTop = callbackStackStart;
    vm.nativeExitDepth = oldExitDepth;
}

void processTimers(void) {
    uint64_t now = getCurrentTimeMs();

    for (int i = 0; i < MAX_TIMERS; i++) {
        SloxTimer* t = &timerMgr.entries[i];

        if (t->active && !t->running && now >= t->fireAtMs) {
            int id = t->id;
            uint64_t intervalMs = t->intervalMs;
            Value callback = t->callback;

            // Keep the slot reserved but ineligible while the callback runs.
            // This prevents a nested processTimers() call from firing the same
            // timer again, and prevents a replacement timer from reusing it.
            t->running = true;
            runTimerCallback(callback);

            if (t->active && t->id == id && intervalMs > 0) {
                t->fireAtMs = getCurrentTimeMs() + intervalMs;
                t->running = false;
            } else {
                t->active = false;
                t->running = false;
                t->callback = NIL_VAL;
            }

            break;
        }
    }
}

//@ Timer
// Timer class base
void initTimerClass(void) {
    ObjClass* timerClass = defineBuiltinClass("Timer", NULL, NULL, true);

    defineNativeMethod(timerClass->obj.klass, "_start", timerStartNative);
    defineNativeMethod(timerClass->obj.klass, "_stop", timerStopNative);
    defineNativeMethod(timerClass->obj.klass, "_stop_all", timerStopAllNative);
}

void markTimerRoots(void) {
    for (int i = 0; i < MAX_TIMERS; i++) {
        if (timerMgr.entries[i].active || timerMgr.entries[i].running) {
            markValue(timerMgr.entries[i].callback);
        }
    }
}

uint64_t getNextTimerDelayMs(void) {
    uint64_t now = getCurrentTimeMs();
    uint64_t minFire = UINT64_MAX;

    for (int i = 0; i < MAX_TIMERS; i++) {
        SloxTimer* t = &timerMgr.entries[i];
        if (t->active && !t->running) {
            if (t->fireAtMs <= now) return 0;
            if (t->fireAtMs < minFire) {
                minFire = t->fireAtMs;
            }
        }
    }

    return (minFire == UINT64_MAX) ? UINT64_MAX : (minFire - now);
}

bool hasActiveTimers(void) {
    for (int i = 0; i < MAX_TIMERS; i++) {
        SloxTimer* t = &timerMgr.entries[i];
        if (t->active && !t->running) return true;
    }
    return false;
}

void serviceEvents(void) {
    processTimers();
    process_pending_signals();
}

void sleepMsWithEvents(int64_t totalMs) {
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);

    for (;;) {
        serviceEvents();

        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        int64_t elapsed = (int64_t)(now.tv_sec - start.tv_sec) * 1000
                        + (int64_t)(now.tv_nsec - start.tv_nsec) / 1000000;
        int64_t remaining = totalMs - elapsed;
        if (remaining <= 0) break;

        int64_t slice = remaining > SLOX_EVENT_SLICE_MS
            ? SLOX_EVENT_SLICE_MS
            : remaining;
        struct timespec req = {
            .tv_sec = (time_t)(slice / 1000),
            .tv_nsec = (long)(slice % 1000) * 1000000L
        };
        // EINTR is fine: the loop services events on the next iteration.
        nanosleep(&req, NULL);
    }
}

int pollWithEvents(struct pollfd* fds, nfds_t nfds, int timeoutMs) {
    struct timespec start;
    if (timeoutMs > 0) clock_gettime(CLOCK_MONOTONIC, &start);

    for (;;) {
        int slice;

        if (timeoutMs < 0) {
            slice = SLOX_EVENT_SLICE_MS;
        } else if (timeoutMs == 0) {
            slice = 0;
        } else {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            int64_t elapsed = (int64_t)(now.tv_sec - start.tv_sec) * 1000
                            + (int64_t)(now.tv_nsec - start.tv_nsec) / 1000000;
            int64_t remaining = (int64_t)timeoutMs - elapsed;
            if (remaining <= 0) {
                slice = 0;
            } else {
                slice = remaining > SLOX_EVENT_SLICE_MS
                    ? SLOX_EVENT_SLICE_MS
                    : (int)remaining;
            }
        }

        int result = poll(fds, nfds, slice);
        int pollErrno = errno;
        serviceEvents();

        if (result > 0) return result;
        if (result < 0) {
            if (pollErrno == EINTR) continue;
            errno = pollErrno;
            return result;
        }

        // result == 0: this slice timed out.
        if (timeoutMs == 0) return 0;

        if (timeoutMs > 0) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            int64_t elapsed = (int64_t)(now.tv_sec - start.tv_sec) * 1000
                            + (int64_t)(now.tv_nsec - start.tv_nsec) / 1000000;
            if (elapsed >= timeoutMs) return 0;
        }
    }
}

void awaitTimers(void) {
    while (hasActiveTimers()) {
        uint64_t delay = getNextTimerDelayMs();

        if (delay != UINT64_MAX && delay > 0) {
            if (delay > SLOX_EVENT_SLICE_MS) delay = SLOX_EVENT_SLICE_MS;

            struct timespec req = {
                .tv_sec = (time_t)(delay / 1000),
                .tv_nsec = (long)((delay % 1000) * 1000000)
            };
            nanosleep(&req, NULL);
        }
        serviceEvents();
    }
}

/* ------------------------------------------------------------------------- */
/* Backend keep-alive                                                        */
/* ------------------------------------------------------------------------- */

static BackendPumpFn backendPump = NULL;
static volatile sig_atomic_t backendStopFlag = 0;
static bool backendRunning = false;

static const int backendStopSignals[] = {
#ifdef SIGINT
    SIGINT,
#endif
#ifdef SIGTERM
    SIGTERM,
#endif
#ifdef SIGHUP
    SIGHUP,
#endif
};

#define BACKEND_STOP_SIGNAL_COUNT \
    ((int)(sizeof(backendStopSignals) / sizeof(backendStopSignals[0])))

static struct sigaction backendOldActions[BACKEND_STOP_SIGNAL_COUNT];
static int backendInstalledSignals[BACKEND_STOP_SIGNAL_COUNT];
static int backendInstalledCount = 0;

void backendRegisterPump(BackendPumpFn pump) {
    backendPump = pump;
}

void backendUnregisterPump(BackendPumpFn pump) {
    if (backendPump == pump) {
        backendPump = NULL;
    }
}

void backendRequestStop(void) {
    backendStopFlag = 1;
}

bool backendIsStopRequested(void) {
    return backendStopFlag != 0;
}

static void backendStopSignalHandler(int sig) {
    (void)sig;
    backendStopFlag = 1;
}

// SIGINT/SIGTERM/SIGHUP stop the backend cleanly so at_exit() hooks can run.
// A signal that the script already traps is left alone; the callback decides
// whether to call System.stop_backend().
static void backendInstallStopSignals(void) {
    backendInstalledCount = 0;

    for (int i = 0; i < BACKEND_STOP_SIGNAL_COUNT; i++) {
        int sig = backendStopSignals[i];
        if (sig <= 0 || sig >= MAX_SIGNALS) continue;
        if (!IS_NIL(signal_callbacks[sig])) continue;

        struct sigaction sa = {0};
        sa.sa_handler = backendStopSignalHandler;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = SA_RESTART;

        if (sigaction(sig, &sa, &backendOldActions[backendInstalledCount]) == 0) {
            backendInstalledSignals[backendInstalledCount] = sig;
            backendInstalledCount++;
        }
    }
}

static void backendRestoreStopSignals(void) {
    for (int i = 0; i < backendInstalledCount; i++) {
        // Do not clobber a handler that a callback installed while the
        // backend was running.
        struct sigaction current;
        if (sigaction(backendInstalledSignals[i], NULL, &current) == 0 &&
                current.sa_handler == backendStopSignalHandler) {
            sigaction(backendInstalledSignals[i], &backendOldActions[i], NULL);
        }
    }
    backendInstalledCount = 0;
}

bool backendRun(void) {
    if (backendRunning) return false;

    backendRunning = true;
    backendStopFlag = 0;
    backendInstallStopSignals();

    while (!backendStopFlag) {
        bool dispatched = false;
        if (backendPump != NULL) {
            dispatched = backendPump();
        }

        serviceEvents();
        if (backendStopFlag) break;

        uint64_t delayMs = SLOX_EVENT_SLICE_MS;
        if (hasActiveTimers()) {
            uint64_t timerDelay = getNextTimerDelayMs();
            if (timerDelay < delayMs) delayMs = timerDelay;
        }
        if (dispatched && delayMs > 1) delayMs = 1;
        if (delayMs == 0) delayMs = 1;

        struct timespec req = {
            .tv_sec = (time_t)(delayMs / 1000),
            .tv_nsec = (long)(delayMs % 1000) * 1000000L
        };
        // EINTR from a stop or trapped signal wakes us immediately.
        nanosleep(&req, NULL);
    }

    backendRestoreStopSignals();
    backendStopFlag = 0;

    // The backend is over. Cancel timers so the normal end-of-script
    // awaitTimers() does not restart the event loop.
    timerStopAllNative(0, NULL);

    backendRunning = false;
    return true;
}


void native_sigusr1_handler(int sig) {
    (void)sig;
    fprintf(stderr, "\n================ LIVE C/LOX STACK TRACE (SIGUSR1) ================\n");
    if (vm.frameCount == 0) {
        fprintf(stderr, "  [VM is idle or initializing]\n");
    } else {
        for (int i = vm.frameCount - 1; i >= 0; i--) {
            CallFrame* frame = &vm.frames[i];
            ObjFunction* function = frame->closure->function;
            size_t instruction = frame->ip - function->chunk.code - 1;
            int line = getLine(&function->chunk, instruction);

            const char* file = function->filename ? function->filename->chars : "unknown";
            const char* fnName = (function->name == NULL) ? "script" : function->name->chars;

            fprintf(stderr, "  [%s:%d] in %s%s\n",
                    file, line, fnName, (function->name == NULL) ? "" : "()");
        }
    }
    fprintf(stderr, "==================================================================\n");
}

/*
void native_sigusr1_handler(int sig) {
    (void)sig;
    fprintf(stderr, "\n=== SIGUSR1: VM Stack Trace ===\n");
    for (int i = vm.frameCount - 1; i >= 0; i--) {
        CallFrame* frame = &vm.frames[i];
        ObjFunction* function = frame->closure->function;
        size_t instruction = frame->ip - function->chunk.code - 1;
        int line = getLine(&function->chunk, instruction);
        const char* fnName = function->name ? function->name->chars : "<script>";
        fprintf(stderr, "  frame [%d] in %s() line %d\n", i, fnName, line);
    }
    fprintf(stderr, "===============================\n");
}

// In main():
signal(SIGUSR1, handle_sigusr1);
*/

#include <time.h>
#include <signal.h>
#include <stdio.h>
#include <stdbool.h>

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

void awaitTimers(void) {
    while (hasActiveTimers()) {
        uint64_t delay = getNextTimerDelayMs();

        if (delay != UINT64_MAX && delay > 0) {
            if (delay > 20) delay = 20;

            struct timespec req = {
                .tv_sec = (time_t)(delay / 1000),
                .tv_nsec = (long)((delay % 1000) * 1000000)
            };
            nanosleep(&req, NULL);
        }
        serviceEvents();
    }
}

/*
void runBackend(void) {
    while (hasActiveTimers() || vm.keepBackendAlive) {
        process_pending_signals();
        processTimers();

        if (!hasActiveTimers() && !vm.keepBackendAlive) break;

        uint64_t delayMs = getNextTimerDelayMs();
        if (delayMs > 0 && delayMs != UINT64_MAX) {
            if (delayMs > 50) delayMs = 50;

            struct timespec req = {
                .tv_sec = (time_t)(delayMs / 1000),
                .tv_nsec = (long)((delayMs % 1000) * 1000000)
            };
            nanosleep(&req, NULL);
        }
    }
}
*/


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

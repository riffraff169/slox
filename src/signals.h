#ifndef slox_signal_h
#define slox_signal_h

#include <stdio.h>
#include <stdlib.h>
#include <signal.h>

#include "value.h"
#include "object.h"
#include "vm.h"

#define MAX_SIGNALS 32

extern volatile sig_atomic_t pending_signals[MAX_SIGNALS];
extern Value signal_callbacks[MAX_SIGNALS];

#define MAX_TIMERS 256

typedef struct {
    int id;
    uint64_t fireAtMs;
    uint64_t intervalMs;
    Value callback;
    bool active;
    bool running;
} SloxTimer;

typedef struct {
    SloxTimer entries[MAX_TIMERS];
    int nextId;
} TimerManager;

Value lox_signal_trap(int argCount, Value* args);
void process_pending_signals();
bool has_pending_signals(void);

// Run due timers and pending signal callbacks. This is safe to call from
// native code as long as any GC-managed object it uses is still reachable
// from the VM stack (arguments are, because they live on the stack).
void serviceEvents(void);
Value timerStopNative(int argCount, Value* args);
Value timerStartNative(int argCount, Value* args);
uint64_t getCurrentTimeMs(void);
void processTimers(void);
uint64_t getNextTimerDelayMs(void);
void initTimerClass(void);
void markTimerRoots(void);
bool hasActiveTimers(void);
void awaitTimers(void);
void native_sigusr1_handler(int sig);

#endif

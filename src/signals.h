#ifndef slox_signal_h
#define slox_signal_h

#include <stdio.h>
#include <stdlib.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <poll.h>

#include "value.h"
#include "object.h"
#include "vm.h"

#define MAX_SIGNALS 32

// Maximum time a blocking native call waits before servicing timers and
// signal callbacks again.
#define SLOX_EVENT_SLICE_MS 20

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

// Sleep for totalMs, servicing events between SLOX_EVENT_SLICE_MS slices.
void sleepMsWithEvents(int64_t totalMs);

// poll() wrapper that services events every SLOX_EVENT_SLICE_MS.
// timeoutMs < 0 blocks until an fd is ready, 0 polls once, > 0 is an overall
// deadline.
int pollWithEvents(struct pollfd* fds, nfds_t nfds, int timeoutMs);

// Backend keep-alive.
//
// System.run_backend() runs backendRun() until a stop is requested by
// System.stop_backend(), gi.quit(), or an untrapped SIGINT/SIGTERM/SIGHUP.
// A module that owns an event source (for example GI's GMainContext) can
// register a pump that is called on every backend iteration.
typedef bool (*BackendPumpFn)(void);

void backendRegisterPump(BackendPumpFn pump);
void backendUnregisterPump(BackendPumpFn pump);
void backendRequestStop(void);
bool backendIsStopRequested(void);

// Returns false if a backend is already running.
bool backendRun(void);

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

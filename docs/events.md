# Timers and signals

slox runs timers (`Timer`) and signal callbacks (`Signal.trap`) on the same
thread as the interpreter. There is no backend thread and no preemption: Lox
code only runs when the interpreter gives it control. This document describes
where that happens and how blocking native calls cooperate with it.

## Where events are serviced

| Context | What services events |
| --- | --- |
| Normal bytecode execution | `run()` calls `processTimers()` and `process_pending_signals()` every `0x3ff` (1024) instructions. |
| Blocking native calls | The helpers below call `serviceEvents()` between short waits. |
| `System.run_backend()` | Runs `serviceEvents()` and any registered module pump until a stop is requested. |
| After the script returns | `runFile()` calls `awaitTimers()`, which services due timers and signals until no timers remain. |
| GTK / GLib main loop | `gi.loop()` services timers and signals on every iteration. |

`serviceEvents()` is defined in `src/signals.c`:

```c
void serviceEvents(void) {
    processTimers();
    process_pending_signals();
}
```

Because everything is single-threaded, a timer or signal callback may run in
the middle of a blocking native call. Callbacks save and restore the VM stack
and `nativeExitDepth`, so the enclosing native call keeps working, but the
callback can still observe or mutate whatever the native is working on.

## Keeping the process alive: System.run_backend()

By default slox exits when the script ends, after `awaitTimers()` drains the
timers that are still active. A script that wants to keep running without a
`while (true)` loop calls `System.run_backend()` at the end:

```lox
import "gi";

var window = ...;
gi.connect(window, "close-request", fun(...) {
  gi.quit();
});

System.run_backend();
// The backend takes control here. Put cleanup in at_exit().
```

`System.run_backend()` loops and:

- services due timers and pending signal callbacks,
- calls the pump registered by a loaded module; importing `gi` registers a pump
  that dispatches the default `GMainContext`, so GTK events run too,
- sleeps for `SLOX_EVENT_SLICE_MS` (20 ms) between iterations.

It returns when one of these happens:

- `System.stop_backend()` is called, typically from a timer or signal callback,
- `gi.quit()` is called (for example from a window's close handler),
- an untrapped `SIGINT`, `SIGTERM`, or `SIGHUP` arrives.

When the backend returns, all active timers are cancelled so the normal
end-of-script `awaitTimers()` does not restart the event loop. Put work that
must happen after the backend ends in `at_exit()`:

```lox
require("timer.lox");

at_exit(fun() {
  print "shutting down";
});

Timer.setTimeout(1000, fun() {
  System.stop_backend();
});

System.run_backend();
// "shutting down" runs from the at_exit() hook after the backend returns.
```

A signal that the script traps with `Signal.trap()` is left alone: the backend
does not auto-stop for it. The callback can call `System.stop_backend()` when
it wants the backend to end.

## Blocking calls that cooperate

These native calls wait in `SLOX_EVENT_SLICE_MS` (20 ms) slices and call
`serviceEvents()` between slices:

- `System.sleep()`
- `Process.run()` (fork + `waitpid`, instead of blocking `system()`)
- `Process.capture()` (reads the child's pipe with `read()` after `poll()`)
- `Process.wait()` (`waitpid(..., WNOHANG)` loop)
- `Process.read()` (polls the descriptor before reading)
- `IO.poll()` (chunks the timeout)
- blocking `IO.recv()` (polls for readability first; honors `SO_RCVTIMEO`)
- blocking `IO.accept()` (polls the listening socket first)
- `IO.connect()` with a timeout (chunks the connect wait)

Non-blocking sockets keep their immediate-return behavior. For example,
`IO.recv()` on a socket with `O_NONBLOCK` still returns immediately instead of
waiting in slices.

## What is still not preemptible

The cooperative model only covers calls that explicitly service events. These
can still delay timers and signals for the duration of the call:

- FFI calls (`ffi` module) into arbitrary C code.
- Long-running SQLite statements (`sqlite` module).
- libpq queries (`pg` module).
- TLS/BearSSL reads and writes (`ssl` module) that block on a socket.
- The REPL's `readline()` prompt while waiting for input.
- Any custom native that loops for a long time without calling
  `serviceEvents()`.

If one of these matters, add event servicing around its wait loop the same way
the core natives do. For a new blocking native:

```c
// Sleep/wait a slice:
sleepMsWithEvents(ms);

// Wait for a descriptor:
struct pollfd pfd = { .fd = fd, .events = POLLIN };
int ready = pollWithEvents(&pfd, 1, timeoutMs);  // -1 = block

// Or service between arbitrary steps:
serviceEvents();
```

## Safety notes

- `serviceEvents()` can allocate and trigger a garbage collection. A native
  must keep any GC-managed object it still needs reachable from the VM stack
  (native arguments already are) or rooted with `pushTemp()`.
- `process_pending_signals()` runs each callback to completion and restores
  the stack, so it is safe to call from native code. It used to leave the
  callback frame for the outer `run()` loop; that only worked when called from
  the run loop itself.
- A callback may close or reuse a descriptor that a blocking native is waiting
  on. That is normal application-level reentrancy, but it means callbacks
  should not assume the surrounding native has finished.
- Timers and signals remain global (`timerMgr`, `pending_signals`,
  `signal_callbacks`). The interpreter is single-threaded by design; this is
  not intended to become thread-safe state.

## Example

```lox
require("timer.lox");

var ticks = 0;
Timer.setInterval(100, fun() {
  ticks += 1;
  print "tick " + ticks;
});

// System.sleep() services events, so ticks print during the sleep.
System.sleep(0.5);
Timer.cancelAll();
```

Without cooperative servicing, a blocking native would freeze timers until it
returned, even though the instruction-count safepoint checks every 1024
instructions.

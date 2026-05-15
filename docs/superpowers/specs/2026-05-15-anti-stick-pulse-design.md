# Daily Anti-Stick Motor Pulse — Design

**Status:** implemented in v1.2.8 (2026-05-15)
**Date:** 2026-05-15
**Target version:** v1.2.8 (head was already at v1.2.7 when this spec was written; spec originally said v1.2.4)

## Problem

If the pump motor sits idle for more than ~24 h it can stick on first start (mechanical seizure of the impeller / dry-seal stiction). The watering schedule's `interval_days` may be 2..30, so the motor can sit idle for weeks. We need a short daily exercise pulse to keep it free.

## Goals

- Pulse the motor for a short fixed duration once per day at a fixed UTC time.
- Skip the pulse if the regular watering cycle already ran the motor in the last 24 h (motor isn't stuck if it just ran).
- Skip the pulse under existing safety conditions (overflow latched, halt active, watering cycle in progress).
- Send a Telegram notification each time the pulse fires.
- No Telegram command and no HTTP endpoint to trigger the pulse manually — the user explicitly does not want this surface.

## Non-goals

- User-configurable time or duration. Both are compile-time constants. Tuning requires a re-flash.
- Pulse during a watering cycle (the motor is exercising itself).
- Notification on skip — only on fire.

## Design

### Constants (`config.h`)

```cpp
constexpr int      ANTI_STICK_HOUR_UTC                 = 8;        // 08:00 UTC daily
constexpr int      ANTI_STICK_MINUTE_UTC               = 0;
constexpr uint32_t ANTI_STICK_DURATION_MS              = 2000;     // 2s motor pulse
constexpr time_t   ANTI_STICK_SKIP_IF_RAN_WITHIN_SEC   = 24 * 3600;
// Re-use the existing watering grace window for catch-up after boot:
//   include "config.h"  → already defines SCHEDULE_GRACE_MS = 12h
```

### State machine (`WateringController.h`)

Add a third state to the existing controller:

```cpp
enum class WateringState { IDLE, WATERING, EXERCISING };
```

Add events:

```cpp
enum class WateringEvent {
    // ... existing ...
    ExerciseStarted,
    ExerciseCompleted,
};
```

`Aborted` and `OverflowTripped` are reused for exercise-time abort / overflow.

New methods:

```cpp
WateringEvent requestExercise();        // IDLE-only entry to EXERCISING
time_t        lastExerciseUnix() const;
void          setLastExerciseUnix(time_t t);
time_t        nextExerciseUnix() const;
void          setNextExerciseUnix(time_t t);
```

`requestExercise()` rejects (returns `Rejected`) if `state_ != IDLE`, `overflow_latched_`, or `halted_`. It does **not** consult soil. On success it sets `state_ = EXERCISING`, captures `motor_start_ms_`, calls `hal_.motorOn()`, returns `ExerciseStarted`.

`tick()` is extended:
- If `state_ == EXERCISING` and `(now - motor_start_ms_) > ANTI_STICK_DURATION_MS`: `motorOff()`, `state_ = IDLE`, `last_exercise_unix_ = hal_.unixNow()`, return `ExerciseCompleted`.
- Otherwise (within window) return `None`.

`watchdogCheck()` is extended:
- If `state_ == EXERCISING` and `(now - motor_start_ms_) > ANTI_STICK_DURATION_MS + GLOBAL_WATCHDOG_MARGIN_MS`: force `motorOff()`, `state_ = IDLE`, return `WatchdogTripped` (existing semantics — orchestrator triggers `ESP.restart()`).

`onOverflowTrip()` extends its motor-on branch to include EXERCISING (motor off, latch persisted, return `OverflowTripped`). `last_exercise_unix_` is **not** advanced — same convention as the watering side, where `OverflowTripped` does not advance `last_run_unix` either (verified in `WateringController::exitToIdleNoLastRunUpdate` and `main.cpp` `handleEvent` — `OverflowTripped` only calls `persistState()`, not `recomputeNextRun()`. Note: `CLAUDE.md` claims the opposite; the code is correct, the doc is stale).

`abort()` is extended to handle EXERCISING the same way as WATERING: `motorOff()`, `state_ = IDLE`, return `Aborted`. `last_exercise_unix_` not advanced.

`requestManual()` and `requestScheduled()` get one extra rejection: if `state_ == EXERCISING`, return `Rejected`. The exercise will finish in <2 s; the user can retry.

### Scheduling

No new scheduler function needed. The existing `Scheduler::computeNextRun(now, last_exercise_unix, interval_days=1, hour=8, minute=0)` produces the right answer for the daily cadence. `Scheduler::shouldFireNow(now, next_exercise_unix, SCHEDULE_GRACE_MS)` is reused as-is.

### Persistence (`PersistedState.h`)

Add one field:

```cpp
struct PersistedState {
    time_t last_run_unix;
    time_t next_run_unix;
    bool   overflow_latched;
    int    consecutive_skips_wet;
    time_t last_exercise_unix;   // NEW — 0 = never run
};
```

Migration: `fromJson()` currently requires all 4 keys present. Relax the check for `last_exercise_unix` only — if missing, default to 0. Existing `/state.json` files load without error. (The other 4 keys remain required.)

`defaults()` returns 0 for the new field.

`toJson()` always emits the new field.

### Orchestrator wiring (`main.cpp`)

In Core 1 `loop()`, after the existing schedule check (when `state == IDLE`), add a parallel exercise check:

```cpp
if (controller.state() == WateringState::IDLE) {
    time_t now = unixNow();
    // 1. Existing watering scheduler check (unchanged)
    // 2. Exercise scheduler check
    auto decision = Scheduler::shouldFireNow(now, controller.nextExerciseUnix(), SCHEDULE_GRACE_MS);
    if (decision == Scheduler::Decision::FIRE) {
        bool recently_watered = (now - controller.lastRunUnix()) < ANTI_STICK_SKIP_IF_RAN_WITHIN_SEC
                                && controller.lastRunUnix() > Scheduler::LAST_RUN_UNIX_SANITY_FLOOR;
        if (!recently_watered) {
            auto ev = controller.requestExercise();
            handleEvent(ev);   // see below
        }
        // Always advance next_exercise_unix, whether we fired or skipped.
        // (If requestExercise was rejected by safety gate, ExerciseCompleted
        //  branch in handleEvent never runs, so we recompute here too.)
        controller.setNextExerciseUnix(
            Scheduler::computeNextRun(now, now, 1,
                                      ANTI_STICK_HOUR_UTC, ANTI_STICK_MINUTE_UTC));
        PersistedState::save(snapshotState());
    } else if (decision == Scheduler::Decision::SKIP_RECOMPUTE) {
        // boot-after-long-outage path — silently catch up
        controller.setNextExerciseUnix(
            Scheduler::computeNextRun(now, now, 1,
                                      ANTI_STICK_HOUR_UTC, ANTI_STICK_MINUTE_UTC));
        PersistedState::save(snapshotState());
    }
}
```

`tick()` already covers EXERCISING; no change to the existing `state == WATERING` tick branch.

`handleEvent(WateringEvent ev)` extension:
- `ExerciseStarted` → log "anti-stick pulse start", queue Telegram "Anti-stick pulse started (2s)".
- `ExerciseCompleted` → log "anti-stick pulse complete", queue Telegram "Anti-stick pulse complete (2s)", persist (`last_exercise_unix` was advanced inside the controller). **Does not recompute `next_exercise_unix`** — that already happened at fire-time in `loop()` (single source of truth, avoids double-recompute).
- All other events: behavior unchanged. (`Aborted` and `OverflowTripped` already do the right thing — they just fire from EXERCISING instead of WATERING; the user-facing message is the same.)

Boot-time wiring in `setup()`:
- Load `last_exercise_unix` from PersistedState (already loaded as part of the struct).
- `controller.setLastExerciseUnix(state.last_exercise_unix)`.
- Compute initial `next_exercise_unix` via `Scheduler::computeNextRun(now, last_exercise_unix, 1, 8, 0)`.

### HTTP API

No new endpoint. `GET /api/status` JSON is extended to include:

```json
"exercise": {
  "last_unix": 1747296000,
  "next_unix": 1747382400
}
```

This gives the user visibility (e.g., to confirm the device knows about the schedule) without exposing a manual trigger.

### Telegram

No new command. No change to `/menu`, `/help`, `getBotCommandsJson`. The notification-only nature is the requirement.

### Metrics

No change. The pulse will appear as a 2-second `motor_on=true` window in the existing metrics; whether it's captured depends on the 10s active-push interval. The Telegram notification is the source of truth, not Prometheus.

## Safety analysis

| Layer | Behavior under EXERCISING |
|-------|---------------------------|
| L1 Overflow | Trip handled; motor off, latch persisted, no `last_exercise_unix` advance. |
| L2 Per-cycle cap | Replaced by `ANTI_STICK_DURATION_MS` (2s, hardcoded). |
| L3 Global watchdog | `ANTI_STICK_DURATION_MS + GLOBAL_WATCHDOG_MARGIN_MS` (2s + 5s). Same `ESP.restart()` on overrun. |
| L4 Boot motor-off | Unchanged — still runs first. |
| L5 Halt | Blocks `requestExercise()`. |

The pulse is gated by every existing safety layer. No new failure modes.

## Edge cases

- **Boot at 09:00 UTC after device was off all night:** `next_exercise_unix` was 08:00 today. `shouldFireNow` returns FIRE if delta ≤ 12h. The 24h-skip check applies as normal — if regular watering ran today before the outage, skip and recompute for tomorrow.
- **Boot at 22:00 UTC, missed today's 08:00:** `delta_s` exceeds 12h grace → `SKIP_RECOMPUTE` → silently set `next_exercise_unix` for tomorrow 08:00.
- **First-ever boot (no `/state.json`):** `last_exercise_unix = 0`. `computeNextRun` falls into the sanity-floor branch and aligns to next 08:00 UTC > now.
- **RTC reads epoch (battery failed):** `last_exercise_unix` may be 0 or near-epoch. The sanity-floor check (`LAST_RUN_UNIX_SANITY_FLOOR = 2023-11-14`) used for the watering scheduler also covers `last_exercise_unix` since we reuse `computeNextRun`. Until the RTC is fixed via `/settime`, the device will compute pulse times relative to broken time, which is acceptable — once time is set, recompute happens on the next loop tick that hits the schedule check.
- **Exercise fires at the exact same minute as a regular watering cycle:** `requestExercise` rejects because `state == WATERING`. `next_exercise_unix` is still advanced (silent skip); next opportunity is tomorrow.
- **`/halt` issued mid-exercise:** halt sets the flag but does not abort an in-flight cycle (existing behavior — `halted_` is checked at request time, not in `tick()`). The 2s pulse runs to completion. Acceptable; the user can `/stop` if they want to interrupt.
- **`/stop` mid-exercise:** existing `abort()` path fires `Aborted`. `last_exercise_unix` not advanced. `next_exercise_unix` is not advanced by the abort path either, so the loop will re-evaluate on the next tick — but `now > next_exercise_unix` is no longer true after the previous loop already advanced it (the loop's "always advance after FIRE" branch ran when we entered EXERCISING). So no double-fire. *Verify in tests.*

## Tests (`test/test_watering_controller.cpp`)

New cases:
- `requestExercise_from_idle_starts_motor_and_returns_ExerciseStarted`
- `requestExercise_from_watering_returns_Rejected`
- `requestExercise_when_overflow_latched_returns_Rejected`
- `requestExercise_when_halted_returns_Rejected`
- `tick_during_exercise_under_cap_returns_None`
- `tick_during_exercise_over_cap_returns_ExerciseCompleted_and_advances_last_exercise_unix`
- `watchdog_during_exercise_beyond_limit_returns_WatchdogTripped`
- `overflow_during_exercise_returns_OverflowTripped_and_does_not_advance_last_exercise_unix`
- `abort_during_exercise_returns_Aborted_and_does_not_advance_last_exercise_unix`
- `requestManual_when_exercising_returns_Rejected`
- `requestScheduled_when_exercising_returns_Rejected`

New cases (`test/test_persisted_state.cpp`):
- `loads_old_state_json_without_last_exercise_unix_field` (defaults to 0)
- `roundtrips_last_exercise_unix`

New cases (`test/test_scheduler.cpp`):
- None — `computeNextRun` is reused with `interval_days=1`. Existing tests cover the math.

## Out of scope

- Backend metrics-proxy update for `motor_exercise` event (no payload change anyway — it's just `motor_on` for 2s).
- Grafana dashboard panel for exercise events.
- Configuration of pulse time/duration via Telegram or HTTP.

## Version bump

`config.h` → `FIRMWARE_VERSION = "1.2.8"`. Commit message format: `v1.2.8: daily anti-stick motor pulse at 08:00 UTC`.

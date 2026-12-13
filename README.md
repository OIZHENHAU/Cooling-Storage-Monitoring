# Cooling-Storage-Monitoring

WIF3008 Real-Time Systems group project (Team 08): a cold-storage temperature alarm on a simulated ESP32-C3 using FreeRTOS. It runs on Wokwi.

- **Wokwi project:** https://wokwi.com/projects/482079018094599169
- **Board:** ESP32-C3-DevKitM-1, Arduino framework (arduino-esp32 3.x), FreeRTOS tick rate 1000 Hz (1 tick = 1 ms)

## Wiring ([diagram.json](diagram.json))

| Part | ESP32-C3 pin | Role |
|---|---|---|
| Potentiometer SIG | GPIO3 (ADC) | Temperature probe. 0–4095 maps to −35 °C … −5 °C |
| Red LED (via 220 Ω) | GPIO5 | Alarm indicator |
| Buzzer | GPIO6 | Alarm sound |

## Tasks

| Priority | Task | Type | Trigger / period | Work per job | Deadline |
|---|---|---|---|---|---|
| 6 | AlarmTask (receiver) | event-driven | message on `receiveQueue` | LED and buzzer on/off (µs) | urgent: 20 ms end to end |
| 5 | LinkTask | event-driven | task notification | picks the next message, 10 ms transmission (blocked, no CPU) | – |
| 4 | SensorTask (sender) | periodic | 100 ms | 3 probe readings at +0, +2, +4 ms | 100 ms |
| 3 | DisplayTask | periodic | 500 ms | 5 ms CPU (300 ms in stress) | 500 ms |
| 2 | LoggerTask | periodic | 1000 ms, first release 80 ms | 30 ms CPU and statistics | 1000 ms |
| 1 | PrintTask, SummaryTask | support | `logQueue` / end of run | Serial output | – |

Message path:

```
SensorTask --(FIFOQueue | urgentQueue+routineQueue, plus a task notification)--> LinkTask
  --(10 ms transmission)--> receiveQueue --> AlarmTask
```

Every task sends its trace records to `logQueue` without waiting. Only PrintTask writes to Serial, while holding `serialMutex`.

## Test configuration

All test inputs are the `#define`s at the top of [sketch.ino](sketch.ino). Nothing else changes between runs. Deadlines, the transmission delay and the message generation times are fixed.

| Run | `POLICY_URGENT_FIRST` | `STRESS_TEST` | Purpose | Raw log |
|---|---|---|---|---|
| A | 1 | 0 | Part 2 normal test, Part 3 Urgent-first | [logs/A_normal_urgentfirst.txt](logs/A_normal_urgentfirst.txt) |
| B | 1 | 1 | Part 2 stress test (Display CPU 5 → 300 ms) | [logs/B_stress_urgentfirst.txt](logs/B_stress_urgentfirst.txt) |
| C | 0 | 0 | Part 3 FIFO | [logs/C_normal_fifo.txt](logs/C_normal_fifo.txt) |

The remaining settings are the same in every run:
- `RUN_DURATION_MS = 10000`, so no periodic job is released after 10 s. The summary prints at about 11.1 s, after every deadline has passed.
- `SIMULATE_MODE = 1` forces probe 3 to −10 °C in Sensor jobs 21–30. Job 21 (t = 2100 ms) therefore produces routine messages at +0 and +2 ms and an urgent message at +4 ms (message IDs 64, 65, 66).
- Leave the potentiometer at its default position, below −17 °C. Turning it above −15 °C creates extra urgent events.

## Build and run

**VS Code (Wokwi extension and PlatformIO):**
1. Edit the `#define`s for the run (A, B or C).
2. Build: `pio run` (or `~/.platformio/penv/bin/pio run`). [wokwi.toml](wokwi.toml) points to `.pio/build/esp32c3/firmware.bin`.
3. Command palette → **Wokwi: Start Simulator**. Wait for `=== END ===` (about 11 s of simulated time).
4. Copy the whole Serial Monitor output into the log file for that run.

**Wokwi website:** paste [sketch.ino](sketch.ino) into the project above, set the `#define`s, and press ▶.

## Reading the trace

All times are milliseconds on one board clock (`micros()`), measured from the start of the run (t = 0 is a tick edge).

```
JOB,task,job_id,release_ms,start_ms,finish_ms,start_delay_ms,response_ms,deadline_ms,result
MSG,msg_id,class,job_id,probe,temp_c,event_ms,link_start_ms,link_end_ms,rx_start_ms,rx_finish_ms,e2e_ms,deadline_ms,result,action
```

- start delay = start − release; response = finish − release; e2e = receiver finish − sender event time.
- The order of `MSG` lines is the delivery order at the receiver.
- The summary lists, per periodic task: released, completed, late, still unfinished at the deadline (counted as misses), maximum start delay and maximum response time. It also lists urgent misses (late or never completed), routine maximum e2e, and any dropped messages or trace records.
- Tick to ms: releases use `vTaskDelayUntil` with `pdMS_TO_TICKS(ms)`. At `configTICK_RATE_HZ = 1000`, 1 tick = 1000 / 1000 = 1 ms. Measured times come from `micros()`, not ticks.

## Notes

- Arduino's `tone()` drives the buzzer from its own `toneTask` (priority 10). The alarm job counts as complete once the LED is on and the buzzer command has been issued. `toneTask` is created in `setup()`, so the first alarm doesn't pay for creating it.
- The 10 ms transmission uses a one-shot `esp_timer` and a binary semaphore. LinkTask is blocked during the transmission and uses no CPU.

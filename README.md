# Cooling-Storage-Monitoring
WIF3008 Project

## How to run in VS Code

### One-time setup
1. In VS Code, open the Extensions panel (`Ctrl+Shift+X`) and install **PlatformIO IDE** and **Wokwi Simulator**.
2. Press `F1` or (Ctrl+Shift+P), then run **Wokwi: Request a New License**, sign in on the web page that opens, and click **Get Your License**. The free license lasts about 30 days. When it expires, do this step again.
3. Open this project folder in VS Code and wait until PlatformIO finishes downloading and configuring (watch the bottom-right corner). The first time takes about 5 - 15 minutes.

### Every time you run
1. **Build:** click the **/** (Build) tick button in the blue status bar at the bottom of VS Code, and wait until the terminal shows `[SUCCESS]`.
2. **Run:** open `diagram.json` and press the green **>** button.
3. **See the output:** the Serial Monitor output appears in the panel at the bottom of VS Code.

![The Build tick button in the blue status bar](screenshot/blue-tick-build.png)


> After you change `sketch.ino`, build again (step 1) before you press the green button **>**. Otherwise Wokwi runs the old version.

### Files used
- `sketch.ino`: the program.
- `diagram.json`: the circuit (ESP32-C3, potentiometer on GPIO3, LED on GPIO5, buzzer on GPIO6).
- `platformio.ini`: tells PlatformIO how to build for the ESP32-C3.
- `wokwi.toml`: tells Wokwi where to find the built program.

### Run without installing anything
Open the Wokwi project at https://wokwi.com/projects/482079018094599169, paste in `sketch.ino`, and press the green button **>**.

## Part 2.3: Normal and stress tests

### Test switches
All test inputs are the `#define`s at the top of `sketch.ino`. The defaults in the repository are the Part 3 settings (`BURST_TEST 1`, `STRESS_TEST 0`), so set them as below before a Part 2.3 run and set them back afterwards.

| Switch | Meaning |
|---|---|
| `URGENT_FIRST` | 1 = Urgent-first link policy, 0 = FIFO (Part 3) |
| `BURST_TEST` | 1 = Part 3 burst at Sensor job 2, 0 = no burst (Part 2 runs) |
| `STRESS_TEST` | 0 = normal, 1 = stress. Changes **only** DisplayTask's computation per job, 5 ms → 300 ms |
| `RUN_DURATION_MS` | 10000. No periodic job is released after 10 s; the summary prints at 11.1 s, after every deadline has passed |

### Test runs

| Run | `URGENT_FIRST` | `BURST_TEST` | `STRESS_TEST` | Display work | Run duration | Raw log |
|---|---|---|---|---|---|---|
| Normal | 1 | 0 | 0 | 5 ms | 10 s (summary at 11.1 s) | [logs/part2.3_normal.txt](logs/part2.3_normal.txt) |
| Stress | 1 | 0 | 1 | 300 ms | 10 s (summary at 11.1 s) | [logs/part2.3_stress.txt](logs/part2.3_stress.txt) |

Everything else is the same in both runs:

| Fixed setting | Value |
|---|---|
| Deadlines | urgent alarm 50 ms (end to end), SensorTask 100 ms, DisplayTask 500 ms, LoggerTask 1000 ms |
| Periods | SensorTask 100 ms, DisplayTask 500 ms, LoggerTask 1000 ms (first release at 80 ms) |
| Other workload | LoggerTask 30 ms of computation, 10 ms link transmission, simulated urgent reading (−10 °C) at Sensor job 21 |
| Simulator | Wokwi for VS Code 5.0.0, the `diagram.json` in this repository, potentiometer left at its default position (reads −35 °C) |
| Build | PlatformIO IDE 3.3.4, platform espressif32 9.0.0, board esp32-c3-devkitm-1, FreeRTOS tick 1000 Hz, Serial 921600 baud |
| Code version | `sketch.ino` in the same commit as the logs: `git log -1 -- logs/part2.3_normal.txt` |

Each log also records its own inputs: the `CONFIG` line lists every switch, workload, period and deadline, and the `TICKS` line gives the tick rate and tick-to-ms conversion.

### How to repeat a run
1. Set the switches for the run (table above) and save `sketch.ino`.
2. Build: click **✓ Build**, or run `~/.platformio/penv/bin/pio run`, and wait for `[SUCCESS]`.
3. Open `diagram.json`, press **▶**, and wait for `===== END OF RUN =====`.
4. Copy the whole Serial Monitor output into the log file. It should start with `ESP-ROM` and end with `===== END OF RUN =====`.

The simulation is deterministic: repeating a run with the same switches gives the same timestamps to within a few microseconds.

### Reading the log (Part 2.4)
- **Common clock:** every timestamp is `micros()` on the simulated board, in µs. `T0` in the summary is the first release of every periodic task. Release *k* of a task = T0 + offset + *k* × period.
- **Ticks:** releases use `vTaskDelayUntil` with `pdMS_TO_TICKS(ms)`. At `configTICK_RATE_HZ` = 1000, 1 tick = 1000 / 1000 = 1 ms, so the periods are 100, 500 and 1000 ticks.
- **Job IDs:** each periodic task numbers its jobs from 0. A Sensor line gives both its job ID and the ID of the message it sent, and the receiver (ALARM) line uses the same message ID.
- **Per job:** start delay = start − release; response time = finish − release; MET if response time ≤ deadline. For a message, the release is the sender's event time, so the ALARM line's response time is the end-to-end time. Its queue wait is link start − event time.
- **Summary:** for each task: jobs released, completed, late, still unfinished at the end (counted as misses), maximum start delay and maximum response time. For urgent messages, any that never completed are also counted as misses.

### Results

| Task (deadline) | Jobs | Normal: max response | Stress: max response | Misses (normal / stress) |
|---|---|---|---|---|
| SensorTask (100 ms) | 100 | 2.235 ms | 2.235 ms | 0 / 0 |
| DisplayTask (500 ms) | 20 | 9.368 ms | 324.037 ms | 0 / 0 |
| LoggerTask (1000 ms) | 10 | 36.896 ms | 276.073 ms | 0 / 0 |
| Urgent alarm (50 ms) | 1 | 11.288 ms | 11.280 ms | 0 / 0 |
| Routine messages | 99 | 10.562 ms | 10.558 ms | – |

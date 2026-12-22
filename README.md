# Cooling-Storage-Monitoring
WIF3008 Project: https://wokwi.com/projects/482079018094599169

| No. | Name | Matric Number |
| :---: | :---: | :---: |
| 1. | OI ZHEN HAU | S2111927 |
| 2. | TAN YI TONG | 23004954 |
| 3. | ELYSIA YUNG SHI XI | 23004935 |
| 4. | SU HUI SAN | 23005010 |
| 5. | GOH HAW YEE | 22105316 |

## How to run in VS Code

### One-time setup
1. In VS Code, open the Extensions panel by pressing `Ctrl+Shift+X`, and install **PlatformIO IDE** and **Wokwi Simulator**.
2. Press `F1` or `Ctrl+Shift+P`, then run **Wokwi: Request a New License**, sign in on the web page that opens, and click **Get Your License**. The free license lasts about 30 days. When it expires, do this step again.
3. Open this project folder in VS Code and wait until PlatformIO finishes downloading and configuring. You can watch its progress in the bottom-right corner. The first time takes about 5 - 15 minutes.

### Every time you run
1. **Build:** click the **/** tick button, which is the Build button, in the blue status bar at the bottom of VS Code, and wait until the terminal shows `[SUCCESS]`.
2. **Run:** open `diagram.json` and press the green **>** button.
3. **See the output:** the Serial Monitor output appears in the panel at the bottom of VS Code.

![The Build tick button in the blue status bar](screenshot/blue-tick-build.png)


> After you change `sketch.ino`, build again as in step 1 before you press the green button **>**. Otherwise Wokwi runs the old version.

### Files used
- `sketch.ino`: the program.
- `diagram.json`: the circuit. It has an ESP32-C3 board, a potentiometer on GPIO3, an LED on GPIO5 and a buzzer on GPIO6.
- `platformio.ini`: tells PlatformIO how to build for the ESP32-C3.
- `wokwi.toml`: tells Wokwi where to find the built program.

### Run without installing anything
Open the Wokwi project at https://wokwi.com/projects/482079018094599169, and press the green button **>**. It already has the final version of the code and the circuit.

### Test inputs

- **Potentiometer:** left at its starting position, which reads -35 °C.
- **Simulated hot room:** in every test, Sensor jobs 21 to 23 read -10 °C instead of the potentiometer. These jobs run about 2.1 s into the run. This triggers the alarm at the same time in every run.
- **Burst messages:** only when `BURST_TEST` is 1. They are sent at Sensor job 2, which is 200 ms into the run.

| Message ID | Sent at | Type | Temperature |
| --- | --- | --- | --- |
| 3 | 200 ms | Routine | -20 °C |
| 4 | 202 ms | Routine | -20 °C |
| 5 | 204 ms | Urgent | -10 °C |
| 6 | 206 ms | Urgent | -10 °C |


**How the sent-at time is calculated.** The burst starts at Sensor job 2. Sensor jobs are released every 100 ms, so job 2 starts at 2 × 100 = 200 ms. This comes from `BURST_JOB = 2` and `SENSOR_PERIOD = 100` in `sketch.ino`. Each message then has its own offset in the `BURST[]` table in `sketch.ino`, which is 0, 2, 4 and 6 ms. The sent-at time is the start of the burst plus the offset, so message 3 is sent at 200 + 0 = 200 ms, message 4 at 200 + 2 = 202 ms, message 5 at 200 + 4 = 204 ms and message 6 at 200 + 6 = 206 ms. SensorTask waits for each offset with `vTaskDelayUntil` before it sends the message. The real times printed in the Part 3 logs are a few microseconds later, for example 200019 µs for message 3, because SensorTask needs a short moment to build each message.


## Running the Four Test

There are four tests. They all use the same program. The only difference is three settings, which we call **switches**.

### Where the switches located

Open `sketch.ino` and look near the top, which is around the line 32. You will see these three lines:

```cpp
#define URGENT_FIRST 1
#define BURST_TEST 1
#define STRESS_TEST 0
```

Each switch is the number at the end of its line. It is either `1`, which means on, or `0`, which means off. Change only that number. Do not change anything else in the file.

| Switch | When it is `1` | When it is `0` |
| --- | --- | --- |
| `URGENT_FIRST` | Urgent alarm messages jump ahead of normal messages | Messages are sent in the order they arrive |
| `BURST_TEST` | The program sends 4 messages at once, so they have to wait in line. This test is used to compare FIFO and Urgent-first policy for Part 3 | Messages arrive one at a time, every 100 ms |
| `STRESS_TEST` | A background task is made much busier. It does 300 ms of work instead of 5 ms | The background task does its normal amount of work |

### What to set for each of the test

| Test | `URGENT_FIRST` | `BURST_TEST` | `STRESS_TEST` | Save the output as |
| --- | --- | --- | --- | --- |
| Part 2, Normal Test | 1 | 0 | 0 | `logs/part2_normal_test.txt` |
| Part 2, Stress Test | 1 | 0 | 1 | `logs/part2_stress_test.txt` |
| Part 3, FIFO | 0 | 1 | 0 | `logs/part3_fifo.txt` |
| Part 3, Urgent-First | 1 | 1 | 0 | `logs/part3_urgentfirst.txt` |

For example, for **Part 2, stress**, the three lines should read:

```cpp
#define URGENT_FIRST 1
#define BURST_TEST 0
#define STRESS_TEST 1
```

### Steps for each test

1. Set the three switches for the test, using the table above.
2. Save the `sketch.ino` file.
3. **Build:** click the tick button in the blue bar at the bottom of VS Code. Wait until the terminal says `[SUCCESS]`.
4. **Run:** Open the `diagram.json` and press the green **>** button.
5. **Do not touch the knob** or the potentiometer in the simulation. Its starting position reads -35 °C, which every test expects.
6. **Wait about 12 seconds.** The program runs for 10 seconds, then prints a summary. It is finished when you see `===== END OF RUN =====` at the end of the message.
7. **Save the output:** in the Serial Monitor, select everything from the line starting `Program START` down to `===== END OF RUN =====`. Copy it, paste it into a new text file, and save it in the `logs` folder with the name from the table.
8. Stop the simulation, then move on to the next test.


### What stays the same in every test

You do not need to change these. They are listed so anyone can check that all four tests were run under the same conditions:

- The urgent alarm must finish within **50 ms**.
- Sending one message takes **10 ms**.
- The temperature is read every **100 ms**. The display updates every **500 ms**. The statistics update every **1000 ms**, starting at 80 ms.
- The system clock ticks **1000 times a second**, where 1 tick = 1 ms.


## Submitted version
The submitted version is the tag `v1.0-submission` on the `main` branch:
https://github.com/OIZHENHAU/Cooling-Storage-Monitoring/tree/v1.0-submission

Wokwi project: https://wokwi.com/projects/482079018094599169
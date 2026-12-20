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


## Running the Four Test

There are four tests. They all use the same program. The only difference is three settings, which we call **switches**.

### Where the switches located

Open `sketch.ino` and look near the top, which is around the line 32. You will see these three lines:

```cpp
#define URGENT_FIRST 1
#define BURST_TEST 1
#define STRESS_TEST 0
```

Each switch is the number at the end of its line. It is either `1` (on) or `0` (off). Change only that number. Do not change anything else in the file.

| Switch | When it is `1` | When it is `0` |
| --- | --- | --- |
| `URGENT_FIRST` | Urgent alarm messages jump ahead of normal messages | Messages are sent in the order they arrive |
| `BURST_TEST` | The program sends 4 messages at once, so they have to wait in line. This test is used to compare FIFO and Urgent-first policy for Part 3 | Messages arrive one at a time, every 100 ms |
| `STRESS_TEST` | A background task is made much busier (300 ms of work instead of 5 ms) | The background task does its normal amount of work |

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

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

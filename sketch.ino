#include <Arduino.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <stdarg.h>

/**
 * WIF3008 Group Project Team 08 - Cold Storage Monitoring
 *
 * Tasks and their priority (a higher number runs first):
 * i) AlarmTask (priority 6)
 * - Event-driven. Turns the LED and buzzer on or off and records the response time.
 * ii) LinkTask (priority 5)
 * - Event-driven. Picks the next message and sends it, which takes 10 ms.
 * iii) SensorTask (priority 4)
 * - Periodic, every 100 ms. Reads the temperature and sends a routine or urgent message.
 * iv) DisplayTask (priority 3)
 * - Periodic, every 500 ms. Updates the shown temperature.
 * v) LoggerTask (priority 2)
 * - Periodic, every 1 second. Works out the min, max and average temperature.
 * vi) PrintTask and SummaryTask (priority 1)
 * - The only tasks that print to Serial, so printing never slows down a timed job.
 */

/**
 * Test settings. Only change these between runs.
 * URGENT_FIRST : 1 = Urgent-first policy, 0 = FIFO policy (Part 3).
 * BURST_TEST : 1 = Send the Routine, Routine, Urgent, Urgent burst at Sensor job 2 (Part 3).
 * STRESS_TEST : 0 = Normal test, 1 = Stress test (Part 2.3).
 * RUN_DURATION_MS : How long the test runs. No new periodic job starts after this time (Part 2.3).
 */
#define URGENT_FIRST 1
#define BURST_TEST 1
#define STRESS_TEST 0
#define RUN_DURATION_MS 10000
#define LOG_MESSAGE 1

/**
 * Pins on the ESP32-C3 board.
 * The potentiometer acts as the temperature probe, and the LED and buzzer are the alarm.
 */
const int TEMPERATURE_PIN = 3;
const int LED_PIN = 5;
const int BUZZER_PIN = 6;

/**
 * Alarm thresholds.
 * The alarm turns on above -15'C and turns off again below -17'C.
 * The gap between them stops the alarm from flickering on and off.
 */
const float ALARM_ON_CONDITION = -15.0f;
const float ALARM_OFF_CONDITION = -17.0f;

/**
 * Deadlines, in microseconds. They stay the same in every test.
 * The urgent deadline is 50 ms.
 * Each periodic task must finish before its next period starts.
 */
const uint32_t URGENT_ALARM_DEADLINE_US = 50000;
const uint32_t SENSOR_DEADLINE_US = 100000;
const uint32_t DISPLAY_DEADLINE_US = 500000;
const uint32_t LOGGER_DEADLINE_US = 1000000;

/**
 * How often each periodic task runs, in milliseconds.
 * The Logger starts 80 ms after the others, so the Sensor job at 100 ms interrupts it.
 * The link takes 10 ms to send one message.
 */
const uint32_t SENSOR_PERIOD = 100;
const uint32_t DISPLAY_PERIOD = 500;
const uint32_t LOGGER_PERIOD = 1000;
const uint32_t LOGGER_WAIT_FOR_ARRIVAL_JOB = 80;
const uint32_t LINK_TRANSMISSION_DELAY = 10;

/**
 * How long the Display and Logger tasks use the CPU, in microseconds.
 * The stress test changes only the Display work: 5 ms normally, 300 ms under stress.
 */
#if STRESS_TEST
const uint32_t DISPLAY_WORK_PERIOD = 300000;
#else
const uint32_t DISPLAY_WORK_PERIOD = 5000;
#endif
const uint32_t LOGGER_WORK_PERIOD = 30000;

/**
 * Simulated hot room.
 * When SIMULATE_MODE is true, Sensor jobs 21 to 23 pretend the temperature is -10'C,
 * so every run triggers the alarm at the same time.
 */
const boolean SIMULATE_MODE = true;
const uint32_t SIMULATE_ALARM_JOB = 21;

/**
 * The burst happens at Sensor job 2, which is 200 ms into the run.
 */
const uint32_t BURST_JOB = 2;

/**
 * The two kinds of message.
 * ROUTINE is a normal temperature report. URGENT means the room is too warm.
 */
enum MessageType : uint8_t {
  ROUTINE = 0,
  URGENT = 1
};

/**
 * One message in the burst.
 * offsetMs is how many milliseconds after the burst starts the message is sent.
 */
struct BurstEvent {
  uint32_t offsetMs;
  MessageType type;
  float temperature;
};

/**
 * A message sent from the Sensor, through the Link, to the Alarm.
 * id : unique number for each message.
 * jobId : the Sensor job that created it.
 * type : ROUTINE or URGENT.
 * clearAlarm : true when the sender says the room is cold again.
 * temperature : the reading, in 'C.
 * eventTime : when the message was created.
 * linkStartTime : when the link started sending it.
 * linkEndTime : when the link finished sending it.
 * All times are in microseconds from the start of the run.
 */
struct Message {
  uint32_t id;
  uint32_t jobId;
  MessageType type;
  bool clearAlarm;
  float temperature;
  uint32_t eventTime;
  uint32_t linkStartTime;
  uint32_t linkEndTime;
};

/**
 * The burst used to compare FIFO and Urgent-first (Part 3).
 * Routine at 0 ms, Routine at 2 ms, Urgent at 4 ms and Urgent at 6 ms,
 * so routine messages are already waiting when the urgent ones arrive.
 */
const BurstEvent BURST[] = {
  { 0, ROUTINE, -20.0f },
  { 2, ROUTINE, -20.0f },
  { 4, URGENT, -10.0f },
  { 6, URGENT, -10.0f }
};

/**
 * The number of events in the burst.
 */
const size_t BURST_COUNT = sizeof(BURST) / sizeof(BURST[0]);

/**
 * Counters for one periodic task, used in the summary at the end.
 * completed : how many jobs finished.
 * late : how many finished after their deadline.
 * maxStartDelayUs : the longest wait before a job started (Part 2.5).
 * maxResponseUs : the longest time from release to finish (Part 2.5).
 */
struct JobStats {
  uint32_t completed;
  uint32_t late;
  uint32_t maxStartDelayUs;
  uint32_t maxResponseUs;
};
JobStats sensorStats, displayStats, loggerStats;

/**
 * The timing of one finished periodic job, in microseconds.
 * startDelay = start - release
 * response = finish - release.
 */
struct JobTiming {
  uint32_t startDelay;
  uint32_t response;
  bool met;
};

/**
 * Message counters for the summary: how many were sent, received, late or dropped,
 * and the longest response time for urgent and routine messages.
 * counterMux protects droppedLogLines, because several tasks can add to it.
 */
uint32_t urgentSent = 0, urgentReceived = 0, urgentLate = 0, maxUrgentResponseUs = 0;
uint32_t routineSent = 0, routineReceived = 0, maxRoutineResponseUs = 0;
uint32_t droppedMessages = 0, droppedLogLines = 0;
portMUX_TYPE counterMux = portMUX_INITIALIZER_UNLOCKED;

/**
 * One line of text waiting for PrintTask to print it.
 */
struct LogLine {
  char text[400];
};

/**
 * FreeRTOS objects.
 * FIFOQueue : all messages in arrival order (FIFO policy).
 * urgentQueue : urgent messages only (Urgent-first policy).
 * routineQueue : routine messages only (Urgent-first policy).
 * receiveQueue : messages the link has finished sending, waiting for the Alarm.
 * logQueue : lines of text waiting for PrintTask.
 * linkHandle : lets the Sensor wake up the LinkTask.
 */
QueueHandle_t FIFOQueue;
QueueHandle_t urgentQueue;
QueueHandle_t routineQueue;
QueueHandle_t receiveQueue;
QueueHandle_t logQueue;
TaskHandle_t linkHandle;

/**
 * Shared values set up at the start.
 * initialTemperature : the latest temperature reading, shared by all tasks.
 * iterationPerMiliSeconds : how many empty loops the CPU runs in 1 ms.
 * systemStartTime : the time the run started, in microseconds.
 * startingTick : the FreeRTOS tick when the run started.
 */
volatile float initialTemperature = -20.0f;
uint32_t iterationPerMiliSeconds = 1;
uint32_t systemStartTime;
TickType_t startingTick;

/**
 * The common clock for every task.
 * Returns the number of microseconds since the run started.
 */
static inline uint32_t nowUs() {
  return micros() - systemStartTime;
}

/**
 * Write a log line and pass it to PrintTask.
 * It never waits, so a timed job is never slowed down by printing.
 * If the queue is full, the line is dropped and counted.
 */
void printMessage(const char *format, ...) {
  LogLine line;
  va_list args;
  va_start(args, format);
  vsnprintf(line.text, sizeof(line.text), format, args);
  va_end(args);

  if (xQueueSend(logQueue, &line, 0) != pdTRUE) {
    portENTER_CRITICAL(&counterMux);
    droppedLogLines++;
    portEXIT_CRITICAL(&counterMux);
  }
}

/**
 * Keep the CPU busy for a set time, in microseconds.
 * This pretends the task is doing real work, so it uses CPU time.
 */
void performCPUWork(uint32_t work) {
  uint32_t num_loop = (uint32_t)((uint64_t)iterationPerMiliSeconds * work / 1000);

  for (volatile uint32_t i = 0; i < num_loop; i++) {
    //Empty loop: it only uses up time.
  }
}

/**
 * Measure how fast the CPU runs an empty loop.
 * performCPUWork() uses this to know how many loops make 1 ms of work.
 */
void measureInitialCPUTime() {
  const uint32_t num_loop = 200000;
  uint32_t start_count_time = micros();

  for (volatile uint32_t i = 0; i < num_loop; i++) {

  }
  uint32_t end_count_time = micros();
  uint32_t elapse_time = end_count_time - start_count_time;

  iterationPerMiliSeconds = (uint64_t) ((uint64_t)num_loop * 1000 / (elapse_time ? elapse_time : 1));

}

/**
 * Read the potentiometer and turn it into a temperature.
 * The reading goes from 0 to 4095, and the temperature from -35'C to -5'C.
 */
float readAndConvertTemperature() {
  int input = analogRead(TEMPERATURE_PIN);
  return -35.0f + input * 30.0f / 4095.0f;
}

/**
 * Record one finished periodic job.
 * Works out the start delay (start - release) and response time (finish - release),
 * checks if the job met its deadline and updates the counters.
 * Each task then prints its own log line with these values.
 */
JobTiming recordJob(JobStats &stats, uint32_t release, uint32_t start, uint32_t finish, uint32_t deadline) {
  JobTiming timing;
  timing.startDelay = start - release;
  timing.response = finish - release;
  timing.met = timing.response <= deadline;

  stats.completed++;

  if (!timing.met)  {
    stats.late++;
  }

  if (timing.startDelay > stats.maxStartDelayUs) {
    stats.maxStartDelayUs = timing.startDelay;
  }

  if (timing.response > stats.maxResponseUs) {
    stats.maxResponseUs = timing.response;
  }

  return timing;
}

/**
 * Put a message in the right queue and wake up the LinkTask.
 * Urgent-first: urgent and routine messages go into separate queues.
 * FIFO: every message goes into one queue.
 * If the queue is full, the message is dropped and counted.
 */
void sendMessageToLink(const Message message) {
#if URGENT_FIRST
  QueueHandle_t queue = (message.type == URGENT) ? urgentQueue : routineQueue;

#else
  QueueHandle_t queue = FIFOQueue;

#endif
  //xQueueSend copies the message into the queue. It returns pdTRUE if it worked.
  if (xQueueSend(queue, &message, 0) == pdTRUE) {
    if (message.type == URGENT) {
      urgentSent++;

    } else {
      routineSent++;

    }

    xTaskNotifyGive(linkHandle);

  //The queue was full, so the message could not be added.
  } else {
    droppedMessages++;
    printMessage("Message with id: %lu was drop due to the queue was full.", (unsigned long)message.id);

  }
}

/**
 * AlarmTask (receiver, priority 6).
 * Waits for a message from the link.
 * An urgent message turns the LED and buzzer on.
 * A message with clearAlarm turns them off.
 * Then it records the response time (finish time - event time) and logs a Message line.
 */
void AlarmTask(void *) {
  for (;;) {
    Message message;
    xQueueReceive(receiveQueue, &message, portMAX_DELAY);
    uint32_t processMsgStartTime = nowUs();

    //The room is too warm, so turn the alarm on.
    if (message.type == URGENT) {
      digitalWrite(LED_PIN, HIGH);
      tone(BUZZER_PIN, 1000);

    //The sender says the room is cold again, so switch off the LED and buzzer
    } else if (message.clearAlarm) {
      digitalWrite(LED_PIN, LOW);
      noTone(BUZZER_PIN);

    }

    uint32_t processMsgFinishTime = nowUs();
    uint32_t response_time = processMsgFinishTime - message.eventTime;
    //Queue wait: event -> link start
    uint32_t queue_wait = message.linkStartTime - message.eventTime;
    //Start delay: event -> alarm start
    uint32_t start_delay = processMsgStartTime - message.eventTime;

    if (message.type != URGENT && message.clearAlarm) {
      printMessage("The message with id : %lu has caused the LED and buzzer to switch off.", (unsigned long)message.id);
    }

    //Log the response time: finish time - event time.
    if (message.type == URGENT) {
      bool met = response_time <= URGENT_ALARM_DEADLINE_US;
      urgentReceived++;

      if (!met) {
        urgentLate++;
      }

      if (response_time > maxUrgentResponseUs) {
        maxUrgentResponseUs = response_time;

      }

      printMessage("ALARM ON with message id = %lu with event time = %lu, link start time = %lu, link end time = %lu, start time = %lu, completion time = %lu, queue wait = %.3f ms, start delay = %.3f ms, and response time = %.3f ms and it %s the deadline (%lu ms).",
                   (unsigned long)message.id, (unsigned long)message.eventTime,
                   (unsigned long)message.linkStartTime, (unsigned long)message.linkEndTime,
                   (unsigned long)processMsgStartTime, (unsigned long)processMsgFinishTime,
                   queue_wait / 1000.0, start_delay / 1000.0, response_time / 1000.0,
                   met ? "MET" : "MISS", (unsigned long)(URGENT_ALARM_DEADLINE_US / 1000));

    } else {
      routineReceived++;

      if (response_time > maxRoutineResponseUs) {
        maxRoutineResponseUs = response_time;

      }

      printMessage("ALARM receive a routine message id = %lu with event time = %lu, link start time = %lu, link end time = %lu, start time = %lu, completion time = %lu, queue wait = %.3f ms, start delay = %.3f ms, and the response time = %.3f ms.",
                   (unsigned long)message.id, (unsigned long)message.eventTime,
                   (unsigned long)message.linkStartTime, (unsigned long)message.linkEndTime,
                   (unsigned long)processMsgStartTime, (unsigned long)processMsgFinishTime,
                   queue_wait / 1000.0, start_delay / 1000.0, response_time / 1000.0);

    }
  }
}

/**
 * LinkTask (communication link, priority 5).
 * Wakes up when a message is waiting and picks the next one:
 * Urgent-first checks the urgent queue first, FIFO takes the oldest message.
 * It takes 10 ms to send the message, then passes it to the AlarmTask.
 * Only one message is sent at a time.
 */
void LinkTask(void *) {
  for (;;) {
    ulTaskNotifyTake(pdFALSE, portMAX_DELAY);

    Message currentMessage;
    boolean getMessageFromQueue;

#if URGENT_FIRST
    if (xQueueReceive(urgentQueue, &currentMessage, 0) == pdTRUE ||
                            xQueueReceive(routineQueue, &currentMessage, 0) == pdTRUE) {
      getMessageFromQueue = true;

    } else {
      getMessageFromQueue = false;

    }

#else
    getMessageFromQueue = (xQueueReceive(FIFOQueue, &currentMessage, 0) == pdTRUE);

#endif
    if (!getMessageFromQueue) {
      continue;
    }

    currentMessage.linkStartTime = nowUs();
    //10 ms transmission: sleep for most of it, then wait out the last part exactly.
    TickType_t ticks = pdMS_TO_TICKS(LINK_TRANSMISSION_DELAY);
    if (ticks > 1) {
      vTaskDelay((ticks) - 1);
    }

    while (nowUs() - currentMessage.linkStartTime < LINK_TRANSMISSION_DELAY * 1000) {

    }

    currentMessage.linkEndTime = nowUs();
    xQueueSend(receiveQueue, &currentMessage, portMAX_DELAY);
  }
}

/**
 * SensorTask (sender, priority 4, every 100 ms).
 * Reads the temperature and sends one message to the link.
 * The first reading above -15'C sends an URGENT message.
 * When the room is below -17'C again, it sends a message that clears the alarm.
 * At Sensor job 2 it sends the test burst instead (when BURST_TEST is 1).
 */
void SensorTask(void *) {
  TickType_t lastReleaseTick = startingTick;
  uint32_t messageId = 0;
  boolean isUrgentAlarmSend = false;

  for (uint32_t jobNumber = 0; ; jobNumber++) {
    uint32_t release_time = jobNumber * SENSOR_PERIOD * 1000;

    if (release_time >= RUN_DURATION_MS * 1000UL) {
      break;
    }

    uint32_t start_time = nowUs();

#if BURST_TEST
    if (jobNumber == BURST_JOB) {
      //The offsets are measured from this job's release
      TickType_t burstTick = lastReleaseTick;
      uint32_t prevOffsetMs = 0;
      //Keep a copy of each burst message, and print them after the burst so printing never delays it.
      Message sentBurst[BURST_COUNT];

      for (size_t i = 0; i < BURST_COUNT; i++) {
        uint32_t deltaMs = BURST[i].offsetMs - prevOffsetMs;

        if (deltaMs > 0) {
          vTaskDelayUntil(&burstTick, pdMS_TO_TICKS(deltaMs));
        }
        prevOffsetMs = BURST[i].offsetMs;

        //Build the burst message directly, without checking the temperature.
        Message burstMsg = {};
        burstMsg.id = ++messageId;
        burstMsg.jobId = jobNumber;
        burstMsg.type = BURST[i].type;
        burstMsg.temperature = BURST[i].temperature;

        if (burstMsg.type == URGENT) {
          //The next cold reading switches the alarm off again
          isUrgentAlarmSend = true;
        }

        initialTemperature = burstMsg.temperature;
        burstMsg.eventTime = nowUs();
        sendMessageToLink(burstMsg);
        sentBurst[i] = burstMsg;
      }

      uint32_t burst_completion_time = nowUs();
      JobTiming timing = recordJob(sensorStats, release_time, start_time, burst_completion_time, SENSOR_DEADLINE_US);

      for (size_t i = 0; i < BURST_COUNT; i++) {
        printMessage("Sensor BURST msg id = %lu, offset = %lu ms, event time = %lu, temp = %.1f, type = %s",
                     (unsigned long)sentBurst[i].id, (unsigned long)BURST[i].offsetMs,
                     (unsigned long)sentBurst[i].eventTime, sentBurst[i].temperature,
                     sentBurst[i].type == URGENT ? "URGENT" : "ROUTINE");
      }

      printMessage("Sensor BURST job id = %lu, message ids = %lu-%lu, Release time = %lu, Start Time = %lu, Completion Time = %lu, start delay = %.3f ms, response time = %.3f ms and it %s the deadline (%lu ms).",
                   (unsigned long)jobNumber, (unsigned long)sentBurst[0].id, (unsigned long)sentBurst[BURST_COUNT - 1].id,
                   (unsigned long)release_time, (unsigned long)start_time, (unsigned long)burst_completion_time,
                   timing.startDelay / 1000.0, timing.response / 1000.0,
                   timing.met ? "MET" : "MISS", (unsigned long)(SENSOR_DEADLINE_US / 1000));

      vTaskDelayUntil(&lastReleaseTick, pdMS_TO_TICKS(SENSOR_PERIOD));
      continue;
    }

#endif
    //Normal Temperature Reading
    float currentTemperature = readAndConvertTemperature();

    //Simulated hot room: jobs 21 to 23 pretend the temperature is -10'C.
    if (SIMULATE_MODE && jobNumber >= SIMULATE_ALARM_JOB && jobNumber < SIMULATE_ALARM_JOB + 3) {
      currentTemperature = -10.0f;

    }

    initialTemperature = currentTemperature;

    Message currentMessage = {};
    currentMessage.id = ++messageId;
    currentMessage.jobId = jobNumber;
    currentMessage.temperature = currentTemperature;

    //The frst reading above -15'C sends an UrGENT message.
    if (!isUrgentAlarmSend && currentTemperature > ALARM_ON_CONDITION) {
      isUrgentAlarmSend = true;
      currentMessage.type = URGENT;

    } else {
      // WHen the room is cold again, send a message that clears the alarm.
      if (isUrgentAlarmSend && currentTemperature < ALARM_OFF_CONDITION) {
        isUrgentAlarmSend = false;
        currentMessage.clearAlarm = true;

      }

      currentMessage.type = ROUTINE;
    }

    currentMessage.eventTime = nowUs();
    sendMessageToLink(currentMessage);

    uint32_t completion_time = nowUs();
    JobTiming timing = recordJob(sensorStats, release_time, start_time, completion_time, SENSOR_DEADLINE_US);

    printMessage("Sensor receive a job with id = %lu, message id = %lu, Event Time = %lu, Release time = %lu, Start Time = %lu, Completion Time = %lu, temperature of %.1f and is currently %s, start delay = %.3f ms, response time = %.3f ms and it %s the deadline (%lu ms).",
                 (unsigned long)jobNumber, (unsigned long)currentMessage.id, (unsigned long)currentMessage.eventTime,
                 (unsigned long)release_time, (unsigned long)start_time, (unsigned long)completion_time,
                 currentTemperature, currentMessage.type == URGENT ? "URGENT" : "ROUTINE",
                 timing.startDelay / 1000.0, timing.response / 1000.0,
                 timing.met ? "MET" : "MISS", (unsigned long)(SENSOR_DEADLINE_US / 1000));

    vTaskDelayUntil(&lastReleaseTick, pdMS_TO_TICKS(SENSOR_PERIOD));

  }
  vTaskDelete(NULL);
}

/**
 * DisplayTask (priority 3, every 500 ms).
 * Pretends to update a display by using the CPU for DISPLAY_WORK_PERIOD,
 * then shows the latest temperature.
 * This is the task the stress test makes heavier.
 */
void DisplayTask(void *) {
  TickType_t lastReleaseTick = startingTick;

  for (uint32_t jobNumber = 0; ; jobNumber++) {
    uint32_t release_time = jobNumber * DISPLAY_PERIOD * 1000;

    if (release_time >= RUN_DURATION_MS * 1000UL) {
      //We end of the run
      break;
    }

    uint32_t start_time = nowUs();

    performCPUWork(DISPLAY_WORK_PERIOD);
    float currentTemperature = initialTemperature;
    uint32_t completion_time = nowUs();

    JobTiming timing = recordJob(displayStats, release_time, start_time, completion_time, DISPLAY_DEADLINE_US);

    printMessage("Display task receive a message with id = %lu, Release Time = %lu, Start Time = %lu, Completion Time = %lu, and the current temperature is %.1f, start delay = %.3f ms, response time = %.3f ms and it %s the deadline (%lu ms).",
                 (unsigned long)jobNumber, (unsigned long)release_time, (unsigned long)start_time,
                 (unsigned long)completion_time, currentTemperature,
                 timing.startDelay / 1000.0, timing.response / 1000.0,
                 timing.met ? "MET" : "MISS", (unsigned long)(DISPLAY_DEADLINE_US / 1000));

    vTaskDelayUntil(&lastReleaseTick, pdMS_TO_TICKS(DISPLAY_PERIOD));

  }
  vTaskDelete(NULL);
}

/**
 * LoggerTask (priority 2, every 1 second, starting at 80 ms).
 * Works out the minimum, maximum and average temperature, using 30 ms of CPU time.
 * It starts at 80 ms so the Sensor job at 100 ms interrupts it (shows preemption).
 */
void LoggerTask(void *) {
  TickType_t lastReleaseTick = startingTick;
  //The first job starts 80 ms after the run starts.
  vTaskDelayUntil(&lastReleaseTick, pdMS_TO_TICKS(LOGGER_WAIT_FOR_ARRIVAL_JOB));

  //Temperature statistics.
  float minTemperature = 1000;
  float maxTemperature = -1000;
  float sumOfAllTemperature = 0;
  float averageTemperature = 0;

  for (uint32_t jobNumber = 0; ; jobNumber++) {
    uint32_t release_time = (LOGGER_WAIT_FOR_ARRIVAL_JOB + jobNumber * LOGGER_PERIOD) * 1000;
    
    if (release_time >= RUN_DURATION_MS * 1000UL) {
      break;

    }
    uint32_t start_time = nowUs();

    float currentTemperature = initialTemperature;

    if (currentTemperature < minTemperature) {
      minTemperature = currentTemperature;

    }

    if (maxTemperature < currentTemperature) {
      maxTemperature = currentTemperature;

    }

    sumOfAllTemperature += currentTemperature;
    averageTemperature = sumOfAllTemperature / (jobNumber + 1);

    performCPUWork(LOGGER_WORK_PERIOD);
    uint32_t completion_time = nowUs();

    JobTiming timing = recordJob(loggerStats, release_time, start_time, completion_time, LOGGER_DEADLINE_US);

    printMessage("LOGGER receive a job with id = %lu, Release Time = %lu, Start Time = %lu, Completion Time = %lu, start delay = %.3f ms, response time = %.3f ms and it %s the deadline (%lu ms).",
                 (unsigned long)jobNumber, (unsigned long)release_time, (unsigned long)start_time,
                 (unsigned long)completion_time,
                 timing.startDelay / 1000.0, timing.response / 1000.0,
                 timing.met ? "MET" : "MISS", (unsigned long)(LOGGER_DEADLINE_US / 1000));

    printMessage("The new value for the minimum temperature is %.1f, maximum temperature is %.1f, and the average temperature is %.1f.",
                 minTemperature, maxTemperature, averageTemperature);

    vTaskDelayUntil(&lastReleaseTick, pdMS_TO_TICKS(LOGGER_PERIOD));

  }

  vTaskDelete(NULL);

}

/**
 * PrintTask (priority 1).
 * The only task that prints to Serial during the run.
 * It has the lowest priority, so printing only happens when the CPU is free.
 */
void PrintTask(void *) {
  LogLine line;
  for (;;) {
    xQueueReceive(logQueue, &line, portMAX_DELAY);
    Serial.println(line.text);
  }
}

/**
 * Print one summary row for a periodic task.
 * Shows how many jobs were released, completed, late and unfinished.
 * A job still unfinished at its deadline counts as a miss.
 */
void printSummaryRow(const char *name, const JobStats &stats, uint32_t offsetMs, uint32_t periodMs, uint32_t deadlineUs) {
  uint32_t released = (RUN_DURATION_MS - offsetMs + periodMs - 1) / periodMs;
  //still unfinished at its deadline -> a MISS
  uint32_t unfinished = released - stats.completed;

  printMessage("%s: jobs released = %lu, completed = %lu, late = %lu, unfinished = %lu, deadline misses = %lu, max start delay = %.3f ms, max response time = %.3f ms, deadline = %lu ms.",
               name, (unsigned long)released, (unsigned long)stats.completed,
               (unsigned long)stats.late, (unsigned long)unfinished,
               (unsigned long)(stats.late + unfinished),
               stats.maxStartDelayUs / 1000.0, stats.maxResponseUs / 1000.0,
               (unsigned long)(deadlineUs / 1000));
}

/**
 * SummaryTask (priority 1).
 * Wakes up once, after every deadline in the run has passed (about 11.1 s),
 * and prints the test settings and the results for every task and message type.
 */
void SummaryTask(void *) {
  TickType_t wakeTick = startingTick;
  //The last deadline is the last Logger job: released before RUN_DURATION_MS, deadline 1000 ms later.
  vTaskDelayUntil(&wakeTick, pdMS_TO_TICKS(RUN_DURATION_MS + LOGGER_DEADLINE_US / 1000 + 100));

  printMessage("===== SUMMARY (policy = %s, burst test = %d, stress test = %d, run duration = %lu ms) =====",
               URGENT_FIRST ? "URGENT FIRST" : "FIFO", BURST_TEST, STRESS_TEST, (unsigned long)RUN_DURATION_MS);
  printMessage("T0: the schedule started at board time %lu us (tick %lu). All times above are microseconds after T0. Release k = offset + k * period.",
               (unsigned long)systemStartTime, (unsigned long)startingTick);

  printSummaryRow("SensorTask", sensorStats, 0, SENSOR_PERIOD, SENSOR_DEADLINE_US);
  printSummaryRow("DisplayTask", displayStats, 0, DISPLAY_PERIOD, DISPLAY_DEADLINE_US);
  printSummaryRow("LoggerTask", loggerStats, LOGGER_WAIT_FOR_ARRIVAL_JOB, LOGGER_PERIOD, LOGGER_DEADLINE_US);

  uint32_t urgentNever = urgentSent - urgentReceived;

  printMessage("Urgent messages: generated = %lu, completed = %lu, late = %lu, never completed = %lu, deadline misses = %lu, max response time = %.3f ms, deadline = %lu ms.",
               (unsigned long)urgentSent, (unsigned long)urgentReceived, (unsigned long)urgentLate,
               (unsigned long)urgentNever, (unsigned long)(urgentLate + urgentNever),
               maxUrgentResponseUs / 1000.0, (unsigned long)(URGENT_ALARM_DEADLINE_US / 1000));

  printMessage("Routine messages: generated = %lu, completed = %lu, max response time = %.3f ms.",
               (unsigned long)routineSent, (unsigned long)routineReceived, maxRoutineResponseUs / 1000.0);
  printMessage("Dropped: messages = %lu, log lines = %lu.", (unsigned long)droppedMessages, (unsigned long)droppedLogLines);
  printMessage("===== END OF RUN =====");

  vTaskDelete(NULL);
}

/**
 * Runs once at power-on.
 * Sets up the pins, queues and CPU timing, prints the test settings,
 * starts the clock on a tick edge, and then creates all the tasks.
 */
void setup() {
  //Run setup at the highest priority, so no task starts before everything is ready.
  vTaskPrioritySet(NULL, 7);

  Serial.begin(115200);
  delay(200);
  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, LOW);
  analogReadResolution(12);
  //creates Arduino's tone task now, so the first alarm doesn't pay for it
  noTone(BUZZER_PIN);

  FIFOQueue = xQueueCreate(20, sizeof(Message));
  urgentQueue = xQueueCreate(20, sizeof(Message));
  routineQueue = xQueueCreate(20, sizeof(Message));
  receiveQueue = xQueueCreate(20, sizeof(Message));
  logQueue = xQueueCreate(160, sizeof(LogLine));

  measureInitialCPUTime();

  Serial.printf("Program START with tick rate of %lu Hz, which is one tick for every %.3f ms, policy = %s, %lu of iteration per milliseconds, deadline = %lu.\r\n",
                (unsigned long)configTICK_RATE_HZ, 1000.0 / configTICK_RATE_HZ,
                URGENT_FIRST ? "URGENT FIRST" : "FIFO",
                (unsigned long)iterationPerMiliSeconds, (unsigned long)URGENT_ALARM_DEADLINE_US);

  Serial.printf("CONFIG: URGENT_FIRST = %d, BURST_TEST = %d, STRESS_TEST = %d, run duration = %lu ms, display work = %lu ms, logger work = %lu ms, sensor/display/logger periods = %lu/%lu/%lu ms, logger offset = %lu ms, link transmission = %lu ms, deadlines: urgent alarm = %lu ms, sensor = %lu ms, display = %lu ms, logger = %lu ms, serial baud = 115200.\r\n",
                URGENT_FIRST, BURST_TEST, STRESS_TEST, (unsigned long)RUN_DURATION_MS,
                (unsigned long)(DISPLAY_WORK_PERIOD / 1000), (unsigned long)(LOGGER_WORK_PERIOD / 1000),
                (unsigned long)SENSOR_PERIOD, (unsigned long)DISPLAY_PERIOD, (unsigned long)LOGGER_PERIOD,
                (unsigned long)LOGGER_WAIT_FOR_ARRIVAL_JOB, (unsigned long)LINK_TRANSMISSION_DELAY,
                (unsigned long)(URGENT_ALARM_DEADLINE_US / 1000), (unsigned long)(SENSOR_DEADLINE_US / 1000),
                (unsigned long)(DISPLAY_DEADLINE_US / 1000), (unsigned long)(LOGGER_DEADLINE_US / 1000));

  Serial.printf("TICKS: configTICK_RATE_HZ = %lu, so 1 tick = 1000 / %lu = %.3f ms. Releases use vTaskDelayUntil with pdMS_TO_TICKS(ms): sensor %lu ticks, display %lu ticks, logger %lu ticks. Timestamps are microseconds after T0, the start of the schedule.\r\n",
                (unsigned long)configTICK_RATE_HZ, (unsigned long)configTICK_RATE_HZ, 1000.0 / configTICK_RATE_HZ,
                (unsigned long)pdMS_TO_TICKS(SENSOR_PERIOD), (unsigned long)pdMS_TO_TICKS(DISPLAY_PERIOD),
                (unsigned long)pdMS_TO_TICKS(LOGGER_PERIOD));
                
  Serial.flush();

  TickType_t currentTick = xTaskGetTickCount();

  //Wait until the next tick starts, so every task starts on a clean tick edge.
  while (currentTick == xTaskGetTickCount()) {

  }

  startingTick = xTaskGetTickCount();
  systemStartTime = micros();

  xTaskCreate(AlarmTask, "AlarmTask", 4096, NULL, 6, NULL);
  xTaskCreate(LinkTask, "LinkTask", 4096, NULL, 5, &linkHandle);
  xTaskCreate(SensorTask, "SensorTask", 4096, NULL, 4, NULL);
  xTaskCreate(DisplayTask, "DisplayTask", 4096, NULL, 3, NULL);
  xTaskCreate(LoggerTask, "LoggerTask", 4096, NULL, 2, NULL);
  xTaskCreate(PrintTask, "PrintTask", 4096, NULL, 1, NULL);
  xTaskCreate(SummaryTask, "SummaryTask", 4096, NULL, 1, NULL);

  vTaskDelete(NULL);

}

/**
 * Never runs, because setup() deletes the Arduino loop task.
 * All the work is done by the FreeRTOS tasks above.
 */
void loop() {

}
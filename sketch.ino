#include <Arduino.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <stdarg.h>

/*
WIF3008 Group Project Team 08 - Cold Storage Monitoring
Task with Priority Level:
i) AlarmTask (Priority 5) 
    - Event-Driven task which switch the LED and buzzer ON/OFF. Logs response time
ii) LinkTask (Priority 4) 
    - Event-Driven task which picks the next messages with 10 ms transmission.
iii) SensorTask (Priority 3) 
    - Periodic task that reads the temperature or sent Urgent message every 100 ms.
iv) DisplayTask (Priority 2) 
    - Periodic task that updates the temperature record every 500 ms.
v) LoggerTask (Priority 1)
    - Periodic task that calculate the statistic and the status report every 1 seconds.
Measurement support (Part 2.4):
    - SummaryTask (Priority 1) wakes once after RUN_DURATION_MS + 1100 ms, when every deadline of the run
      has passed, and prints jobs observed, max response time and deadline misses per task.
*/

#define URGENT_FIRST 1        // 1 = Urgent-first policy, 0 = FIFO (Part 3)
#define LOG_MESSAGE 1
#define BURST_TEST 1          // 1 = send the burst at job 2 to show FIFO vs Urgent-first (Part 3), 0 = Part 2 runs
#define STRESS_TEST 0         // 0 = normal test, 1 = stress test (only DISPLAY_WORK_PERIOD changes) (Part 2.3)
#define RUN_DURATION_MS 10000 // no periodic job is released after this time, so every run covers the same window (Part 2.3/2.4)

const int TEMPERATURE_PIN = 3;
const int LED_PIN = 5;
const int BUZZER_PIN = 6;

const float ALARM_ON_CONDITION = -15.0f;
const float ALARM_OFF_CONDITION = -17.0f;

//Deadlines in microseconds. They are fixed for every test and do not depend on STRESS_TEST.
const uint32_t LED_DEADLINE = 50000;          //urgent alarm, end to end from the sensor event
const uint32_t SENSOR_DEADLINE = 100000;      //SensorTask job: 100 ms after its release
const uint32_t DISPLAY_DEADLINE = 500000;     //DisplayTask job: 500 ms after its release
const uint32_t LOGGER_DEADLINE = 1000000;     //LoggerTask job: 1000 ms after its release

const uint32_t SENSOR_PERIOD = 100;
const uint32_t DISPLAY_PERIOD = 500;
const uint32_t LOGGER_PERIOD = 1000;
const uint32_t LOGGER_WAIT_FOR_ARRIVAL_JOB = 80;
const uint32_t LINK_TRANSMISSION_DELAY = 10;

//Estimate how much processing power or CPU time of the display and logger task needed (microseconds)
#if STRESS_TEST
const uint32_t DISPLAY_WORK_PERIOD = 300000;  //stress: 300 ms of computation per Display job
#else
const uint32_t DISPLAY_WORK_PERIOD = 5000;    //normal: 5 ms of computation per Display job
#endif
const uint32_t LOGGER_WORK_PERIOD = 30000;

const boolean SIMULATE_MODE = true;
const uint32_t SIMULATE_ALARM_JOB = 21;

const uint32_t BURST_JOB = 2; //triggers burst on t = 200ms (avoids display and logger)

enum MessageType : uint8_t {
  ROUTINE = 0,
  URGENT = 1
};

struct BurstEvent { //struct for burst events
  uint32_t offsetMs;
  MessageType type;
  float temperature;
};

//Messsage type structure
struct Message {
  uint32_t id;
  MessageType type;
  float temperature;
  uint32_t eventTime;
  uint32_t linkStartTime;
  uint32_t linkEndTime;

};

const BurstEvent BURST[] = {
  { 0, ROUTINE, -20.0f },
  { 2, ROUTINE, -20.0f },
  { 4, URGENT,  -10.0f },
  { 6, URGENT,  -10.0f }
};

const size_t BURST_COUNT = sizeof(BURST) / sizeof(BURST[0]);

//RTOS object
QueueHandle_t FIFOQueue;
QueueHandle_t urgentQueue; 
QueueHandle_t routineQueue;
QueueHandle_t receiveQueue;
SemaphoreHandle_t serialMutex;
TaskHandle_t linkHandle;

//Inittial Set Up
volatile float initialTemperature = -20.0f;
uint32_t iterationPerMiliSeconds = 1;
uint32_t systemStartTime;
TickType_t startingTick;

//===================== Part 2.4: job timing measurement =====================
//Every timestamp comes from one board clock, micros(). Release, start and finish are recorded per job:
//  start delay = start - release, response time = finish - release, MET if response <= deadline.
enum PeriodicTaskId : uint8_t { SENSOR_TASK = 0, DISPLAY_TASK, LOGGER_TASK, NUM_PERIODIC_TASKS };
const char *PERIODIC_TASK_NAMES[NUM_PERIODIC_TASKS] = {"SensorTask", "DisplayTask", "LoggerTask"};
const uint32_t PERIODIC_DEADLINE[NUM_PERIODIC_TASKS] = {SENSOR_DEADLINE, DISPLAY_DEADLINE, LOGGER_DEADLINE};
const uint32_t PERIODIC_PERIOD_MS[NUM_PERIODIC_TASKS] = {SENSOR_PERIOD, DISPLAY_PERIOD, LOGGER_PERIOD};
const uint32_t PERIODIC_OFFSET_MS[NUM_PERIODIC_TASKS] = {0, 0, LOGGER_WAIT_FOR_ARRIVAL_JOB};

//Each task only updates its own entry, so no lock is needed.
struct JobStats {
  uint32_t completed;
  uint32_t late;            //completed after its deadline
  uint32_t maxStartDelay;
  uint32_t maxResponse;
};
JobStats jobStats[NUM_PERIODIC_TASKS];

struct JobTiming {
  uint32_t startDelay;
  uint32_t response;
  boolean met;
};

//Message counters: "generated" is written only by SensorTask, the rest only by AlarmTask.
struct MessageStats {
  uint32_t urgentGenerated, urgentCompleted, urgentLate, maxUrgentResponse;
  uint32_t routineGenerated, routineCompleted, maxRoutineResponse;
};
MessageStats messageStats;

//Compute start delay, response time and deadline outcome of one periodic job, and update its task's counters.
JobTiming measureJob(PeriodicTaskId task, uint32_t release, uint32_t start, uint32_t finish) {
  JobTiming timing;
  timing.startDelay = start - release;
  timing.response = finish - release;
  timing.met = timing.response <= PERIODIC_DEADLINE[task];

  JobStats &stats = jobStats[task];
  stats.completed++;
  if (!timing.met) stats.late++;
  if (timing.startDelay > stats.maxStartDelay) stats.maxStartDelay = timing.startDelay;
  if (timing.response > stats.maxResponse) stats.maxResponse = timing.response;
  return timing;
}

//True when a periodic job released at this time (ms after the start of the schedule) is inside the test window.
boolean insideRunWindow(uint32_t releaseOffsetMs) {
  return releaseOffsetMs < RUN_DURATION_MS;
}


//Print the log message
void printMessage(const char *format, ...) {
  char buffer_array[384];
  va_list args;
  va_start(args, format);
  vsnprintf(buffer_array, sizeof(buffer_array), format, args);
  va_end(args);

  //Hold the new task and wait until one task finish perform printing
  xSemaphoreTake(serialMutex, portMAX_DELAY);
  Serial.println(buffer_array);
  xSemaphoreGive(serialMutex);

}

//Use the CPU for a set amount of work
void performCPUWork(uint32_t work) {
  uint32_t num_loop = (uint32_t)((uint64_t)iterationPerMiliSeconds * work / 1000);

  for (volatile uint32_t i = 0; i < num_loop; i++) {
    //Just let the time flow herre. Which act as the CPU performing work done.
  }
}

//Measures how fast the CPU tuns an empty loop
void measureInitialCPUTime() {
  const uint32_t num_loop = 200000;
  uint32_t start_count_time = micros();

  for (volatile uint32_t i = 0; i < num_loop; i++) {

  }
  uint32_t end_count_time = micros();
  uint32_t elapse_time = end_count_time - start_count_time;
  
  iterationPerMiliSeconds = (uint64_t) ((uint64_t)num_loop * 1000 / (elapse_time ? elapse_time : 1));

}

//Read and convert the the potentiometer reading (a number from 0 to 4095) into a temperature (from −35'C to −5'C).
float readAndConvertTemperature() {
  int input = analogRead(TEMPERATURE_PIN);
  return -35.0f + input * 30.0f / 4095.0f;
}

//Send the message to the link task
void sendMessageToLink(const Message message) {
#if URGENT_FIRST
  QueueHandle_t queue = (message.type == URGENT) ? urgentQueue : routineQueue;

#else
  QueueHandle_t queue = FIFOQueue;

#endif
//xQueueuSend used to put one item into a FreeRTOS queue by coptying the queue into the queue's storage
//pdTRUE return 1 if the mesaage put into the queue successfully. 
  if (xQueueSend(queue, &message, 0) == pdTRUE) {
    xTaskNotifyGive(linkHandle);

  //The queue was full and was not be able to add more message, so print the message that was not added into it
  } else {
    printMessage("Message with id: %lu was drop due to the queue was full.", message.id);

  }
}

//Event-Driven task which switch the LED and buzzer ON/OFF. Logs response time
void AlarmTask(void *) {
  boolean alarmON = false;

  for (;;) {
    Message message;
    xQueueReceive(receiveQueue, &message, portMAX_DELAY);
    uint32_t processMsgStartTime = micros();
    boolean switchedOff = false;

    //When the arrived message was a crititcal event
    if (message.type == URGENT) {
      digitalWrite(LED_PIN, HIGH);
      tone(BUZZER_PIN, 1000);
      alarmON = true;

    //When the arrived message was to switch off the LED and Buzzre
    } else if (alarmON && message.temperature < ALARM_OFF_CONDITION) {
      digitalWrite(LED_PIN, LOW);
      noTone(BUZZER_PIN);
      alarmON = false;
      switchedOff = true;

    }

    uint32_t processMsgFinishTime = micros();
    //The release of the alarm job is the event time of the message that triggers it.
    uint32_t response_time = processMsgFinishTime - message.eventTime;
    uint32_t start_delay = processMsgStartTime - message.eventTime;
    uint32_t queue_wait = message.linkStartTime - message.eventTime;

    if (message.type == URGENT) {
      messageStats.urgentCompleted++;
      if (response_time > LED_DEADLINE) messageStats.urgentLate++;
      if (response_time > messageStats.maxUrgentResponse) messageStats.maxUrgentResponse = response_time;
    } else {
      messageStats.routineCompleted++;
      if (response_time > messageStats.maxRoutineResponse) messageStats.maxRoutineResponse = response_time;
    }

    //Print the switch off statement after the completion time.
    if (switchedOff) {
      printMessage("The message with id : %lu has cuase the LED and buzzer to switch off.", message.id);
    }

    //Fianlly we log the response tiem of the task (Completion Time - Release Tiem)
    if (message.type == URGENT) {
      printMessage("ALARM ON with message id = %lu with event time = %lu, link start time = %lu, link end time = %lu, start time = %lu, completion time = %lu, queue wait = %.3f ms, start delay = %.3f ms, and response time = %.3f ms and it %s the deadline (%lu ms).",
                    message.id, message.eventTime, message.linkStartTime,
                    message.linkEndTime, processMsgStartTime, processMsgFinishTime,
                    queue_wait / 1000.0, start_delay / 1000.0,
                    response_time / 1000.0, response_time <= LED_DEADLINE ? "MET" : "MISS",
                    LED_DEADLINE / 1000);

    } else {
      printMessage("ALARM receive a routine message id = %lu with event time = %lu, link start time = %lu, link end time = %lu, start time = %lu, compeltion time = %lu, queue wait = %.3f ms, start delay = %.3f ms, and the response time = %.3f ms.",
                    message.id, message.eventTime, message.linkStartTime, message.linkEndTime,
                    processMsgStartTime, processMsgFinishTime,
                    queue_wait / 1000.0, start_delay / 1000.0, response_time / 1000.0);

    }
  }
}

//Event-Driven task which picks the next messages with 10 ms transmission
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

    currentMessage.linkStartTime = micros();
    TickType_t ticks = pdMS_TO_TICKS(LINK_TRANSMISSION_DELAY);
    if (ticks > 1) {
      //10 ms transmission
      vTaskDelay((ticks) - 1);
    }
    
    while (micros() - currentMessage.linkStartTime < LINK_TRANSMISSION_DELAY * 1000) {

    }

    currentMessage.linkEndTime = micros();
    xQueueSend(receiveQueue, &currentMessage, portMAX_DELAY);
  }
}

//Periodic task that reads the temperature or sent Urgent message every 100 ms.
void SensorTask(void *) {
  TickType_t lastReleaseTick = startingTick;
  uint32_t jobNumber = 0;
  uint32_t messageId = 0;
  boolean isUrgentAlarmSend = false;

  for (;;) {
    if (!insideRunWindow(jobNumber * SENSOR_PERIOD)) break;
    uint32_t release_time = systemStartTime + jobNumber * SENSOR_PERIOD * 1000;
    uint32_t start_time = micros();

#if BURST_TEST
  if (jobNumber == BURST_JOB) {
    Message sentBurst[BURST_COUNT];
    TickType_t burstTick = xTaskGetTickCount();
    uint32_t prevOffsetMs = 0;

    for (size_t i = 0; i < BURST_COUNT; i++) {
        uint32_t deltaMs = BURST[i].offsetMs - prevOffsetMs;
        if (deltaMs > 0) {
          vTaskDelayUntil(&burstTick, pdMS_TO_TICKS(deltaMs));
        }
        prevOffsetMs = BURST[i].offsetMs;

        //build message directly, bypassing the isUrgentAlarmSend latch
        Message burstMsg = {};
        burstMsg.id = ++messageId;
        burstMsg.type = BURST[i].type;
        burstMsg.temperature = BURST[i].temperature;
        burstMsg.eventTime = micros();

        if (burstMsg.type == URGENT) {
          messageStats.urgentGenerated++;
        } else {
          messageStats.routineGenerated++;
        }

        initialTemperature = burstMsg.temperature;
        sendMessageToLink(burstMsg);
        sentBurst[i] = burstMsg;

        // printMessage("Sensor BURST msg id = %lu, offset = %lu ms, event time = %lu, temp = %.1f, type = %s",
        //              burstMsg.id, BURST[i].offsetMs, burstMsg.eventTime,
        //              burstMsg.temperature, burstMsg.type == URGENT ? "URGENT" : "ROUTINE");
      }

      //The burst job finishes once its last message has been queued.
      uint32_t burst_completion_time = micros();
      JobTiming timing = measureJob(SENSOR_TASK, release_time, start_time, burst_completion_time);

      for (size_t i = 0; i < BURST_COUNT; i++) {
        printMessage("Sensor BURST msg id = %lu, offset = %lu ms, event time = %lu, temp = %.1f, type = %s",
                     sentBurst[i].id, BURST[i].offsetMs, sentBurst[i].eventTime,
                     sentBurst[i].temperature, sentBurst[i].type == URGENT ? "URGENT" : "ROUTINE");
      }

      printMessage("Sensor BURST job id = %lu, message ids = %lu-%lu, Release time = %lu, Start Time = %lu, Completion Time = %lu, start delay = %.3f ms, response time = %.3f ms and it %s the deadline (%lu ms).",
                   jobNumber, sentBurst[0].id, sentBurst[BURST_COUNT - 1].id,
                   release_time, start_time, burst_completion_time,
                   timing.startDelay / 1000.0, timing.response / 1000.0,
                   timing.met ? "MET" : "MISS", SENSOR_DEADLINE / 1000);

      jobNumber++;
      vTaskDelayUntil(&lastReleaseTick, pdMS_TO_TICKS(SENSOR_PERIOD));
      continue;
    }
#endif
    //normal periodic sensing
    float currentTemperature = readAndConvertTemperature();

    //The high priority job will preempts the low priority task, 
    //The sensor may take some time to read, link task take 10 ms transmission 
    //and alarm task might need some time to turn on the LED and buzzer,
    // we save some time to prevent the overlapping in the CPU.
    if (SIMULATE_MODE && jobNumber >= SIMULATE_ALARM_JOB && jobNumber < SIMULATE_ALARM_JOB + 3) {
      currentTemperature = -10.0f;

    } 

    initialTemperature = currentTemperature;

    Message currentMessage = {};
    currentMessage.id = ++messageId;
    currentMessage.temperature = currentTemperature;
    currentMessage.eventTime = micros();

    if (!isUrgentAlarmSend && currentTemperature > ALARM_ON_CONDITION) {
      isUrgentAlarmSend = true;
      currentMessage.type = URGENT;

    } else {
      if (isUrgentAlarmSend && currentTemperature < ALARM_OFF_CONDITION) {
        isUrgentAlarmSend = false;
      }

      currentMessage.type = ROUTINE;
    }

    if (currentMessage.type == URGENT) {
      messageStats.urgentGenerated++;
    } else {
      messageStats.routineGenerated++;
    }

    sendMessageToLink(currentMessage);

    uint32_t completion_time = micros();
    JobTiming timing = measureJob(SENSOR_TASK, release_time, start_time, completion_time);

    printMessage("Sensor receive a job with id = %lu, message id = %lu, Event Time = %lu, Release time = %lu, Start Time = %lu, Completion Time = %lu, temperature of %.1f and is currently %s, start delay = %.3f ms, response time = %.3f ms and it %s the deadline (%lu ms).",
                  jobNumber, currentMessage.id, currentMessage.eventTime, release_time, start_time, completion_time, currentTemperature,
                  currentMessage.type == URGENT ? "URGENT" : "ROUTINE",
                  timing.startDelay / 1000.0, timing.response / 1000.0,
                  timing.met ? "MET" : "MISS", SENSOR_DEADLINE / 1000);

    jobNumber++;
    vTaskDelayUntil(&lastReleaseTick, pdMS_TO_TICKS(SENSOR_PERIOD));

  }
  //The test window is over: no more Sensor jobs are released.
  vTaskDelete(NULL);
}

//Periodic task that updates the remperature record every 500 ms.
void DisplayTask(void *) {
  TickType_t lastReleaseTick = startingTick;
  uint32_t jobNumber = 0;

  for (;;) {
    if (!insideRunWindow(jobNumber * DISPLAY_PERIOD)) break;
    uint32_t release_time = systemStartTime + jobNumber * DISPLAY_PERIOD * 1000;
    uint32_t start_time = micros();
    performCPUWork(DISPLAY_WORK_PERIOD);
    float currentTemperature = initialTemperature;
    uint32_t completion_time = micros();
    JobTiming timing = measureJob(DISPLAY_TASK, release_time, start_time, completion_time);

    printMessage("Display task receive a message with id = %lu, Release Time = %lu, Start Time = %lu, Completion Time = %lu, and the current temperature is %.1f, start delay = %.3f ms, response time = %.3f ms and it %s the deadline (%lu ms).",
                  jobNumber, release_time, start_time, completion_time, currentTemperature,
                  timing.startDelay / 1000.0, timing.response / 1000.0,
                  timing.met ? "MET" : "MISS", DISPLAY_DEADLINE / 1000);

    jobNumber++;
    vTaskDelayUntil(&lastReleaseTick, pdMS_TO_TICKS(DISPLAY_PERIOD));

  }
  //The test window is over: no more Display jobs are released.
  vTaskDelete(NULL);
}

//Periodic task taht calculate the statistic and the status report every 1 seconds.
void LoggerTask(void *) {
  TickType_t lastReleaseTick = startingTick;
  //Wait for every 80 ms for the next task comming
  vTaskDelayUntil(&lastReleaseTick, pdMS_TO_TICKS(LOGGER_WAIT_FOR_ARRIVAL_JOB));
  
  //Calucalte the statistic of the temperature
  uint32_t jobNumber = 0;
  float minTemperature = 1000;
  float maxTemperature = -1000;
  float sumOfAllTemperature = 0;
  float averageTemperature = 0;

  for (;;) {
    if (!insideRunWindow(LOGGER_WAIT_FOR_ARRIVAL_JOB + jobNumber * LOGGER_PERIOD)) break;
    uint32_t release_time = systemStartTime + (LOGGER_WAIT_FOR_ARRIVAL_JOB + jobNumber * LOGGER_PERIOD) * 1000;
    uint32_t start_time = micros();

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
    uint32_t completion_time = micros();
    JobTiming timing = measureJob(LOGGER_TASK, release_time, start_time, completion_time);

    printMessage("LOGGER receive a job with id = %lu, Release Time = %lu, Start Time = %lu, Completion Time = %lu, start delay = %.3f ms, response time = %.3f ms and it %s the deadline (%lu ms).",
                  jobNumber, release_time, start_time, completion_time,
                  timing.startDelay / 1000.0, timing.response / 1000.0,
                  timing.met ? "MET" : "MISS", LOGGER_DEADLINE / 1000);

    printMessage("The new value for the minimum temperature is %.1f, maximum temperature is %.1f, and the average temperature is %.1f.",
                  minTemperature, maxTemperature, averageTemperature);

    jobNumber += 1;
    vTaskDelayUntil(&lastReleaseTick, pdMS_TO_TICKS(LOGGER_PERIOD));
  }
  //The test window is over: no more Logger jobs are released.
  vTaskDelete(NULL);
}

//Part 2.4/2.5: wakes after every deadline of the run has passed and prints the per-workload summary.
//It runs at the lowest priority, after all measured jobs, so it does not affect any measured timing.
void SummaryTask(void *) {
  TickType_t wakeTick = startingTick;
  vTaskDelayUntil(&wakeTick, pdMS_TO_TICKS(RUN_DURATION_MS + LOGGER_DEADLINE / 1000 + 100));

  printMessage("===== SUMMARY (policy = %s, burst test = %d, stress test = %d, run duration = %lu ms) =====",
               URGENT_FIRST ? "URGENT FIRST" : "FIFO", BURST_TEST, STRESS_TEST, (uint32_t)RUN_DURATION_MS);
  //t0: the first release of every periodic task. Release k of a task is at t0 + offset + k * period.
  printMessage("T0: the schedule started at board time %lu us (tick %lu). Release k = T0 + offset + k * period.",
               systemStartTime, (uint32_t)startingTick);

  for (int task = 0; task < NUM_PERIODIC_TASKS; task++) {
    const JobStats &stats = jobStats[task];
    //Jobs are released at offset + k * period for every release time inside the run window.
    uint32_t released = (RUN_DURATION_MS - PERIODIC_OFFSET_MS[task] + PERIODIC_PERIOD_MS[task] - 1) / PERIODIC_PERIOD_MS[task];
    //A job that has not finished by now is still unfinished at its deadline, so it counts as a miss.
    uint32_t unfinished = released - stats.completed;
    printMessage("%s: jobs released = %lu, completed = %lu, late = %lu, unfinished = %lu, deadline misses = %lu, max start delay = %.3f ms, max response time = %.3f ms, deadline = %lu ms.",
                 PERIODIC_TASK_NAMES[task], released, stats.completed, stats.late, unfinished,
                 stats.late + unfinished, stats.maxStartDelay / 1000.0, stats.maxResponse / 1000.0,
                 PERIODIC_DEADLINE[task] / 1000);
  }

  //Urgent messages without a completed response by now are counted as misses as well.
  uint32_t urgentNeverCompleted = messageStats.urgentGenerated - messageStats.urgentCompleted;
  printMessage("Urgent messages: generated = %lu, completed = %lu, late = %lu, never completed = %lu, deadline misses = %lu, max response time = %.3f ms, deadline = %lu ms.",
               messageStats.urgentGenerated, messageStats.urgentCompleted, messageStats.urgentLate,
               urgentNeverCompleted, messageStats.urgentLate + urgentNeverCompleted,
               messageStats.maxUrgentResponse / 1000.0, LED_DEADLINE / 1000);
  printMessage("Routine messages: generated = %lu, completed = %lu, max response time = %.3f ms.",
               messageStats.routineGenerated, messageStats.routineCompleted,
               messageStats.maxRoutineResponse / 1000.0);
  printMessage("===== END OF RUN =====");

  vTaskDelete(NULL);
}


void setup() {
  //To set the null at highest priority first so that no other task can start before everything is ready.
  vTaskPrioritySet(NULL, 6);

  Serial.begin(921600);
  delay(200);
  pinMode(LED_PIN, OUTPUT);
  analogReadResolution(12);

  //Create a serical lock or a mutex. A mutex is a lock that lets only one task 
  //use a shared resource at a time.
  serialMutex = xSemaphoreCreateMutex();
  FIFOQueue = xQueueCreate(20, sizeof(Message));
  urgentQueue = xQueueCreate(20, sizeof(Message));
  routineQueue = xQueueCreate(20, sizeof(Message));
  receiveQueue = xQueueCreate(20, sizeof(Message));

  measureInitialCPUTime();

  Serial.printf("Program START with tick rate of %lu Hz, which is one tick for every %.3f ms, policy = %s, %lu of iteration per milliseconds, deadline = %lu.\r\n",
                (uint32_t)configTICK_RATE_HZ, 1000.0 / configTICK_RATE_HZ,
                URGENT_FIRST ? "URGENT FIRST" : "FIFO",
                iterationPerMiliSeconds, LED_DEADLINE);

  //Part 2.3: every test input, so each log records how to repeat it.
  Serial.printf("CONFIG: URGENT_FIRST = %d, BURST_TEST = %d, STRESS_TEST = %d, run duration = %lu ms, display work = %lu ms, logger work = %lu ms, sensor/display/logger periods = %lu/%lu/%lu ms, logger offset = %lu ms, link transmission = %lu ms, deadlines: urgent alarm = %lu ms, sensor = %lu ms, display = %lu ms, logger = %lu ms, serial baud = 921600.\r\n",
                URGENT_FIRST, BURST_TEST, STRESS_TEST, (uint32_t)RUN_DURATION_MS,
                DISPLAY_WORK_PERIOD / 1000, LOGGER_WORK_PERIOD / 1000,
                SENSOR_PERIOD, DISPLAY_PERIOD, LOGGER_PERIOD, LOGGER_WAIT_FOR_ARRIVAL_JOB, LINK_TRANSMISSION_DELAY,
                LED_DEADLINE / 1000, SENSOR_DEADLINE / 1000, DISPLAY_DEADLINE / 1000, LOGGER_DEADLINE / 1000);

  //Part 2.4: periodic releases use FreeRTOS ticks, all measured times use micros().
  Serial.printf("TICKS: configTICK_RATE_HZ = %lu, so 1 tick = 1000 / %lu = %.3f ms. Releases use vTaskDelayUntil with pdMS_TO_TICKS(ms): sensor %lu ticks, display %lu ticks, logger %lu ticks. Timestamps are micros() on the board clock.\r\n",
                (uint32_t)configTICK_RATE_HZ, (uint32_t)configTICK_RATE_HZ, 1000.0 / configTICK_RATE_HZ,
                (uint32_t)pdMS_TO_TICKS(SENSOR_PERIOD), (uint32_t)pdMS_TO_TICKS(DISPLAY_PERIOD),
                (uint32_t)pdMS_TO_TICKS(LOGGER_PERIOD));

  TickType_t currentTick = xTaskGetTickCount();

  //Wait unitl the current tick haas change
  while (currentTick == xTaskGetTickCount()) {

  }

  startingTick = xTaskGetTickCount();
  systemStartTime = micros();

  //t0 (systemStartTime) is printed in the summary, not here: printing now would delay every first job.

  xTaskCreate(AlarmTask, "AlarmTask", 4096, NULL, 5, NULL);
  xTaskCreate(LinkTask, "LinkTask", 4096, NULL, 4, &linkHandle);
  xTaskCreate(SensorTask, "SensorTask", 4096, NULL, 3, NULL);
  xTaskCreate(DisplayTask, "DisplayTask", 4096, NULL, 2, NULL);
  xTaskCreate(LoggerTask, "LoggerTask", 4096, NULL, 1, NULL);
  xTaskCreate(SummaryTask, "SummaryTask", 4096, NULL, 1, NULL);

  vTaskDelete(NULL);

}

void loop() {
  //delay(10);
}

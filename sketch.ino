#include <Arduino.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>

/*
WIF3008 Group Project Team 08 - Cold Storage Monitoring

Critical event : a temperature probe reads above ALARM_ON_CONDITION (-15 'C).
Completion     : the receiver (AlarmTask) has switched the alarm LED on and issued the buzzer command.
Deadline       : URGENT_DEADLINE_US (20 ms) end-to-end, measured from the sender's event timestamp.

Application tasks (higher number = higher FreeRTOS priority):
  6  AlarmTask   - event-driven receiver. Switches the LED and buzzer ON/OFF, records end-to-end time.
  5  LinkTask    - event-driven link. Picks the next message by policy, 10 ms transmission.
  4  SensorTask  - periodic sender, 100 ms. Reads 3 probes 2 ms apart, one message per probe.
  3  DisplayTask - periodic, 500 ms. Shows the latest temperature (5 ms CPU, 300 ms under stress).
  2  LoggerTask  - periodic, 1000 ms with 80 ms offset. Temperature statistics (30 ms CPU).
Support tasks:
  1  PrintTask   - the only task that writes to Serial. Drains logQueue.
  1  SummaryTask - prints the end-of-run summary.
System tasks outside our control: toneTask (prio 10, drives the buzzer), esp_timer (prio 22).
*/

// ======================= Test configuration (change only these) =======================
#define POLICY_URGENT_FIRST 1      // 0 = FIFO, 1 = Urgent-first             (Part 3)
#define STRESS_TEST         0      // 0 = normal, 1 = stress                 (Part 2.3)
#define RUN_DURATION_MS     10000  // no periodic job is released after this time
#define SIMULATE_MODE       1      // 1 = force probe 3 hot in jobs 21..30 (repeatable alarm)

// ======================= Hardware =======================
const int TEMPERATURE_PIN = 3;
const int LED_PIN = 5;
const int BUZZER_PIN = 6;

const float ALARM_ON_CONDITION = -15.0f;
const float ALARM_OFF_CONDITION = -17.0f;

// ======================= Timing parameters =======================
const uint32_t SENSOR_PERIOD_MS = 100;
const uint32_t DISPLAY_PERIOD_MS = 500;
const uint32_t LOGGER_PERIOD_MS = 1000;
const uint32_t LOGGER_OFFSET_MS = 80;     // Logger runs 80..110 ms, so Sensor job 1 at 100 ms preempts it
const uint32_t NUM_PROBES = 3;
const uint32_t PROBE_SPACING_MS = 2;      // probes at +0, +2, +4 ms after the Sensor release
const uint32_t LINK_TRANSMISSION_US = 10000;

// Deadlines are fixed for every test (they do not depend on STRESS_TEST).
const uint32_t SENSOR_DEADLINE_US = 100000;
const uint32_t DISPLAY_DEADLINE_US = 500000;
const uint32_t LOGGER_DEADLINE_US = 1000000;
const uint32_t URGENT_DEADLINE_US = 20000;

// CPU demand per job, created with a calibrated busy loop. The stress test changes only this one parameter.
#if STRESS_TEST
const uint32_t DISPLAY_WORK_US = 300000;
#else
const uint32_t DISPLAY_WORK_US = 5000;
#endif
const uint32_t LOGGER_WORK_US = 30000;

const uint32_t SIMULATE_ALARM_JOB = 21;
const uint32_t SIMULATE_HOT_JOBS = 10;
const float SIMULATE_HOT_TEMPERATURE = -10.0f;

// ======================= Messages =======================
enum MessageType : uint8_t {
  ROUTINE = 0,
  URGENT = 1
};

struct Message {
  uint32_t id;           // jobId * NUM_PROBES + probe  (unique)
  uint32_t jobId;        // Sensor job that generated it
  uint8_t probe;         // 1..NUM_PROBES
  MessageType type;
  bool clearAlarm;       // sender tells receiver the room is cold again
  float temperature;
  uint32_t eventUs;      // all times: microseconds since systemStartTime
  uint32_t linkStartUs;
  uint32_t linkEndUs;
};

// ======================= Trace records (printed by PrintTask) =======================
enum TaskId : uint8_t { T_SENSOR = 0, T_DISPLAY, T_LOGGER, NUM_PERIODIC };
const char *TASK_NAMES[NUM_PERIODIC] = {"SENSOR", "DISPLAY", "LOGGER"};
const uint32_t TASK_DEADLINE_US[NUM_PERIODIC] = {SENSOR_DEADLINE_US, DISPLAY_DEADLINE_US, LOGGER_DEADLINE_US};
const uint32_t TASK_PERIOD_MS[NUM_PERIODIC] = {SENSOR_PERIOD_MS, DISPLAY_PERIOD_MS, LOGGER_PERIOD_MS};
const uint32_t TASK_OFFSET_MS[NUM_PERIODIC] = {0, 0, LOGGER_OFFSET_MS};

enum RecordKind : uint8_t { REC_JOB, REC_MSG, REC_STATS };
enum AlarmAction : uint8_t { ACT_NONE, ACT_ON, ACT_OFF };

struct TraceRecord {
  RecordKind kind;
  uint8_t task;                         // REC_JOB
  uint8_t action;                       // REC_MSG
  uint32_t jobId;                       // REC_JOB
  uint32_t releaseUs, startUs, finishUs;
  Message msg;                          // REC_MSG
  float minT, maxT, avgT;               // REC_STATS
};

// ======================= Statistics (one writer per field) =======================
struct PeriodicStats {
  uint32_t completed;
  uint32_t late;             // completed after the deadline
  uint32_t maxStartDelayUs;
  uint32_t maxResponseUs;
};
PeriodicStats periodicStats[NUM_PERIODIC];  // written only by the owning task

struct MessageStats {
  uint32_t urgentGenerated, routineGenerated, droppedAtLink;  // written by SensorTask
  uint32_t urgentCompleted, urgentLate, maxUrgentE2EUs;       // written by AlarmTask
  uint32_t routineCompleted, maxRoutineE2EUs;                 // written by AlarmTask
};
MessageStats msgStats;

uint32_t droppedTraceRecords = 0;  // several writers -> updated in a critical section
portMUX_TYPE statsMux = portMUX_INITIALIZER_UNLOCKED;

// ======================= RTOS objects =======================
QueueHandle_t FIFOQueue;      // FIFO policy: all messages in arrival order
QueueHandle_t urgentQueue;    // Urgent-first policy: urgent class
QueueHandle_t routineQueue;   // Urgent-first policy: routine class
QueueHandle_t receiveQueue;   // link -> receiver
QueueHandle_t logQueue;       // all tasks -> PrintTask
SemaphoreHandle_t serialMutex;
SemaphoreHandle_t txDoneSemaphore;  // given by the 10 ms transmission timer
esp_timer_handle_t txTimer;
TaskHandle_t linkHandle;

// ======================= Shared state =======================
volatile float latestTemperature = -20.0f;
uint32_t iterationPerMiliSeconds = 1;
uint32_t systemStartTime;   // micros() at the tick edge where every release is anchored
TickType_t startingTick;

// Common board clock: microseconds since the start of the run.
static inline uint32_t nowUs() {
  return micros() - systemStartTime;
}

// Queue one trace record for PrintTask without ever blocking the caller.
void trace(const TraceRecord &record) {
  if (xQueueSend(logQueue, &record, 0) != pdTRUE) {
    portENTER_CRITICAL(&statsMux);
    droppedTraceRecords++;
    portEXIT_CRITICAL(&statsMux);
  }
}

//Use the CPU for a set amount of work (in microseconds)
void performCPUWork(uint32_t work) {
  uint32_t num_loop = (uint32_t)((uint64_t)iterationPerMiliSeconds * work / 1000);

  for (uint32_t i = 0; i < num_loop; i++) {
    __asm__ __volatile__("");  //stops the compiler from removing the loop
    //Just let the time flow here. Which act as the CPU performing work done.
  }
}

//Measures how fast the CPU runs an empty loop
void measureInitialCPUTime() {
  const uint32_t num_loop = 200000;
  uint32_t start_count_time = micros();

  for (uint32_t i = 0; i < num_loop; i++) {
    __asm__ __volatile__("");  //stops the compiler from removing the loop
  }
  uint32_t end_count_time = micros();
  uint32_t elapse_time = end_count_time - start_count_time;

  iterationPerMiliSeconds = (uint32_t)((uint64_t)num_loop * 1000 / (elapse_time ? elapse_time : 1));
}

//Read and convert the potentiometer reading (a number from 0 to 4095) into a temperature (from -35'C to -5'C).
float readAndConvertTemperature() {
  int input = analogRead(TEMPERATURE_PIN);
  return -35.0f + input * 30.0f / 4095.0f;
}

//Send the message to the link task
void sendMessageToLink(const Message &message) {
#if POLICY_URGENT_FIRST
  QueueHandle_t queue = (message.type == URGENT) ? urgentQueue : routineQueue;
#else
  QueueHandle_t queue = FIFOQueue;
#endif

  //One notification per queued message, so the link takes exactly one message per notification.
  if (xQueueSend(queue, &message, 0) == pdTRUE) {
    xTaskNotifyGive(linkHandle);
  } else {
    msgStats.droppedAtLink++;
  }
}

// Called from the esp_timer task when the 10 ms transmission time has elapsed.
void onTransmissionDone(void *) {
  xSemaphoreGive(txDoneSemaphore);
}

// ======================= Application tasks =======================

//Event-driven receiver: switches the LED and buzzer ON/OFF and records the end-to-end time.
void AlarmTask(void *) {
  for (;;) {
    Message message;
    xQueueReceive(receiveQueue, &message, portMAX_DELAY);
    uint32_t rxStart = nowUs();
    AlarmAction action = ACT_NONE;

    if (message.type == URGENT) {
      //Completion of the critical job: LED on and buzzer command issued (toneTask drives the buzzer).
      digitalWrite(LED_PIN, HIGH);
      tone(BUZZER_PIN, 1000);
      action = ACT_ON;
    } else if (message.clearAlarm) {
      digitalWrite(LED_PIN, LOW);
      noTone(BUZZER_PIN);
      action = ACT_OFF;
    }

    uint32_t rxFinish = nowUs();
    uint32_t e2e = rxFinish - message.eventUs;

    if (message.type == URGENT) {
      msgStats.urgentCompleted++;
      if (e2e > URGENT_DEADLINE_US) msgStats.urgentLate++;
      if (e2e > msgStats.maxUrgentE2EUs) msgStats.maxUrgentE2EUs = e2e;
    } else {
      msgStats.routineCompleted++;
      if (e2e > msgStats.maxRoutineE2EUs) msgStats.maxRoutineE2EUs = e2e;
    }

    TraceRecord record = {};
    record.kind = REC_MSG;
    record.action = action;
    record.msg = message;
    record.startUs = rxStart;
    record.finishUs = rxFinish;
    trace(record);
  }
}

//Event-driven link: selects the next message by policy and transmits it for 10 ms.
void LinkTask(void *) {
  for (;;) {
    ulTaskNotifyTake(pdFALSE, portMAX_DELAY);

    Message currentMessage;
    bool getMessageFromQueue;

#if POLICY_URGENT_FIRST
    //A waiting urgent message goes ahead of a waiting routine one. Each class keeps arrival order.
    getMessageFromQueue = (xQueueReceive(urgentQueue, &currentMessage, 0) == pdTRUE ||
                           xQueueReceive(routineQueue, &currentMessage, 0) == pdTRUE);
#else
    getMessageFromQueue = (xQueueReceive(FIFOQueue, &currentMessage, 0) == pdTRUE);
#endif
    if (!getMessageFromQueue) {
      continue;
    }

    //Transmission: the link is blocked (no CPU used) until the one-shot timer fires after 10 ms.
    currentMessage.linkStartUs = nowUs();
    esp_timer_start_once(txTimer, LINK_TRANSMISSION_US);
    xSemaphoreTake(txDoneSemaphore, portMAX_DELAY);
    currentMessage.linkEndUs = nowUs();

    xQueueSend(receiveQueue, &currentMessage, portMAX_DELAY);
  }
}

void recordPeriodicJob(TaskId task, uint32_t jobId, uint32_t release, uint32_t start, uint32_t finish) {
  PeriodicStats &s = periodicStats[task];
  uint32_t startDelay = start - release;
  uint32_t response = finish - release;
  s.completed++;
  if (response > TASK_DEADLINE_US[task]) s.late++;
  if (startDelay > s.maxStartDelayUs) s.maxStartDelayUs = startDelay;
  if (response > s.maxResponseUs) s.maxResponseUs = response;

  TraceRecord record = {};
  record.kind = REC_JOB;
  record.task = task;
  record.jobId = jobId;
  record.releaseUs = release;
  record.startUs = start;
  record.finishUs = finish;
  trace(record);
}

//Periodic sender: every 100 ms reads 3 probes 2 ms apart and sends one message per probe.
void SensorTask(void *) {
  TickType_t lastReleaseTick = startingTick;
  bool alarmLatched = false;

  for (uint32_t jobId = 0;; jobId++) {
    uint32_t release = jobId * SENSOR_PERIOD_MS * 1000;
    if (release >= RUN_DURATION_MS * 1000UL) break;
    uint32_t start = nowUs();

    TickType_t probeTick = lastReleaseTick;
    float jobMaxTemperature = -1000.0f;

    for (uint32_t probe = 1; probe <= NUM_PROBES; probe++) {
      if (probe > 1) {
        vTaskDelayUntil(&probeTick, pdMS_TO_TICKS(PROBE_SPACING_MS));
      }

      float temperature = readAndConvertTemperature();
      if (SIMULATE_MODE && probe == NUM_PROBES &&
          jobId >= SIMULATE_ALARM_JOB && jobId < SIMULATE_ALARM_JOB + SIMULATE_HOT_JOBS) {
        temperature = SIMULATE_HOT_TEMPERATURE;
      }
      latestTemperature = temperature;
      if (temperature > jobMaxTemperature) jobMaxTemperature = temperature;

      Message message = {};
      message.id = jobId * NUM_PROBES + probe;
      message.jobId = jobId;
      message.probe = (uint8_t)probe;
      message.temperature = temperature;

      if (!alarmLatched && temperature > ALARM_ON_CONDITION) {
        alarmLatched = true;
        message.type = URGENT;
        msgStats.urgentGenerated++;
      } else {
        message.type = ROUTINE;
        msgStats.routineGenerated++;
        //After the last probe of a job: if the whole room is cold again, tell the receiver to clear the alarm.
        if (probe == NUM_PROBES && alarmLatched && jobMaxTemperature < ALARM_OFF_CONDITION) {
          alarmLatched = false;
          message.clearAlarm = true;
        }
      }

      message.eventUs = nowUs();  //event generation time
      sendMessageToLink(message);
    }

    recordPeriodicJob(T_SENSOR, jobId, release, start, nowUs());
    vTaskDelayUntil(&lastReleaseTick, pdMS_TO_TICKS(SENSOR_PERIOD_MS));
  }
  vTaskDelete(NULL);
}

//Periodic task that updates the displayed temperature every 500 ms.
void DisplayTask(void *) {
  TickType_t lastReleaseTick = startingTick;

  for (uint32_t jobId = 0;; jobId++) {
    uint32_t release = jobId * DISPLAY_PERIOD_MS * 1000;
    if (release >= RUN_DURATION_MS * 1000UL) break;
    uint32_t start = nowUs();

    performCPUWork(DISPLAY_WORK_US);
    float shown = latestTemperature;
    (void)shown;  //the display value itself is not part of the timing evidence

    recordPeriodicJob(T_DISPLAY, jobId, release, start, nowUs());
    vTaskDelayUntil(&lastReleaseTick, pdMS_TO_TICKS(DISPLAY_PERIOD_MS));
  }
  vTaskDelete(NULL);
}

//Periodic task that calculates the temperature statistics every 1 second.
void LoggerTask(void *) {
  TickType_t lastReleaseTick = startingTick;
  vTaskDelayUntil(&lastReleaseTick, pdMS_TO_TICKS(LOGGER_OFFSET_MS));

  float minTemperature = 1000;
  float maxTemperature = -1000;
  float sumOfAllTemperature = 0;

  for (uint32_t jobId = 0;; jobId++) {
    uint32_t release = (LOGGER_OFFSET_MS + jobId * LOGGER_PERIOD_MS) * 1000;
    if (release >= RUN_DURATION_MS * 1000UL) break;
    uint32_t start = nowUs();

    float currentTemperature = latestTemperature;
    if (currentTemperature < minTemperature) minTemperature = currentTemperature;
    if (currentTemperature > maxTemperature) maxTemperature = currentTemperature;
    sumOfAllTemperature += currentTemperature;

    performCPUWork(LOGGER_WORK_US);
    uint32_t finish = nowUs();

    recordPeriodicJob(T_LOGGER, jobId, release, start, finish);

    TraceRecord stats = {};
    stats.kind = REC_STATS;
    stats.jobId = jobId;
    stats.minT = minTemperature;
    stats.maxT = maxTemperature;
    stats.avgT = sumOfAllTemperature / (jobId + 1);
    trace(stats);

    vTaskDelayUntil(&lastReleaseTick, pdMS_TO_TICKS(LOGGER_PERIOD_MS));
  }
  vTaskDelete(NULL);
}

// ======================= Support tasks =======================

// Format microseconds as milliseconds with 3 decimals, without floating point.
const char *ms(char *buf, uint32_t us) {
  snprintf(buf, 16, "%lu.%03lu", (unsigned long)(us / 1000), (unsigned long)(us % 1000));
  return buf;
}

void printLine(const char *line) {
  xSemaphoreTake(serialMutex, portMAX_DELAY);
  Serial.println(line);
  xSemaphoreGive(serialMutex);
}

//The only writer to Serial during the run, at the lowest priority so printing never delays a timed job.
void PrintTask(void *) {
  char line[200];
  char a[16], b[16], c[16], d[16], e[16], f[16];

  for (;;) {
    TraceRecord r;
    xQueueReceive(logQueue, &r, portMAX_DELAY);

    if (r.kind == REC_JOB) {
      uint32_t deadline = TASK_DEADLINE_US[r.task];
      uint32_t response = r.finishUs - r.releaseUs;
      snprintf(line, sizeof(line), "JOB,%s,%lu,%s,%s,%s,%s,%s,%lu,%s",
               TASK_NAMES[r.task], (unsigned long)r.jobId,
               ms(a, r.releaseUs), ms(b, r.startUs), ms(c, r.finishUs),
               ms(d, r.startUs - r.releaseUs), ms(e, response),
               (unsigned long)(deadline / 1000), response <= deadline ? "MET" : "MISS");
    } else if (r.kind == REC_MSG) {
      const Message &m = r.msg;
      uint32_t e2e = r.finishUs - m.eventUs;
      const char *result = "-";
      char deadline[8] = "-";
      if (m.type == URGENT) {
        result = e2e <= URGENT_DEADLINE_US ? "MET" : "MISS";
        snprintf(deadline, sizeof(deadline), "%lu", (unsigned long)(URGENT_DEADLINE_US / 1000));
      }
      const char *action = r.action == ACT_ON ? "ALARM_ON" : (r.action == ACT_OFF ? "ALARM_OFF" : "-");
      snprintf(line, sizeof(line), "MSG,%lu,%c,%lu,%u,%.1f,%s,%s,%s,%s,%s,%s,%s,%s,%s",
               (unsigned long)m.id, m.type == URGENT ? 'U' : 'R', (unsigned long)m.jobId, m.probe,
               m.temperature, ms(a, m.eventUs), ms(b, m.linkStartUs), ms(c, m.linkEndUs),
               ms(d, r.startUs), ms(e, r.finishUs), ms(f, e2e), deadline, result, action);
    } else {
      snprintf(line, sizeof(line), "STATS,LOGGER,%lu,min=%.1f,max=%.1f,avg=%.1f",
               (unsigned long)r.jobId, r.minT, r.maxT, r.avgT);
    }
    printLine(line);
  }
}

//Wakes after every deadline of the run has passed and prints the per-workload summary.
void SummaryTask(void *) {
  TickType_t wake = startingTick;
  vTaskDelayUntil(&wake, pdMS_TO_TICKS(RUN_DURATION_MS + LOGGER_DEADLINE_US / 1000 + 100));
  while (uxQueueMessagesWaiting(logQueue) > 0) {
    vTaskDelay(pdMS_TO_TICKS(10));
  }
  vTaskDelay(pdMS_TO_TICKS(50));  //let PrintTask finish its last line

  char line[200];
  char a[16], b[16];
  xSemaphoreTake(serialMutex, portMAX_DELAY);
  Serial.println("=== SUMMARY ===");
  snprintf(line, sizeof(line), "CONFIG,policy=%s,stress=%d,display_work_ms=%lu,run_ms=%lu,tick_hz=%lu,1_tick_ms=%.3f",
           POLICY_URGENT_FIRST ? "URGENT_FIRST" : "FIFO", STRESS_TEST,
           (unsigned long)(DISPLAY_WORK_US / 1000), (unsigned long)RUN_DURATION_MS,
           (unsigned long)configTICK_RATE_HZ, 1000.0 / configTICK_RATE_HZ);
  Serial.println(line);

  Serial.println("TASK,released,completed,late,unfinished,misses,max_start_delay_ms,max_response_ms,deadline_ms");
  for (int t = 0; t < NUM_PERIODIC; t++) {
    const PeriodicStats &s = periodicStats[t];
    //Releases are at offset + k*period for every release before RUN_DURATION_MS.
    uint32_t released = (RUN_DURATION_MS - TASK_OFFSET_MS[t] + TASK_PERIOD_MS[t] - 1) / TASK_PERIOD_MS[t];
    uint32_t unfinished = released - s.completed;  //still unfinished at its deadline -> counted as a miss
    snprintf(line, sizeof(line), "%s,%lu,%lu,%lu,%lu,%lu,%s,%s,%lu",
             TASK_NAMES[t], (unsigned long)released, (unsigned long)s.completed, (unsigned long)s.late,
             (unsigned long)unfinished, (unsigned long)(s.late + unfinished),
             ms(a, s.maxStartDelayUs), ms(b, s.maxResponseUs), (unsigned long)(TASK_DEADLINE_US[t] / 1000));
    Serial.println(line);
  }

  uint32_t urgentNever = msgStats.urgentGenerated - msgStats.urgentCompleted;
  Serial.println("MSG_URGENT,generated,completed,late,never_completed,misses,max_e2e_ms,deadline_ms");
  snprintf(line, sizeof(line), "URGENT,%lu,%lu,%lu,%lu,%lu,%s,%lu",
           (unsigned long)msgStats.urgentGenerated, (unsigned long)msgStats.urgentCompleted,
           (unsigned long)msgStats.urgentLate, (unsigned long)urgentNever,
           (unsigned long)(msgStats.urgentLate + urgentNever), ms(a, msgStats.maxUrgentE2EUs),
           (unsigned long)(URGENT_DEADLINE_US / 1000));
  Serial.println(line);
  Serial.println("MSG_ROUTINE,generated,completed,max_e2e_ms");
  snprintf(line, sizeof(line), "ROUTINE,%lu,%lu,%s",
           (unsigned long)msgStats.routineGenerated, (unsigned long)msgStats.routineCompleted,
           ms(a, msgStats.maxRoutineE2EUs));
  Serial.println(line);
  snprintf(line, sizeof(line), "DROPPED,link_queue=%lu,trace_records=%lu",
           (unsigned long)msgStats.droppedAtLink, (unsigned long)droppedTraceRecords);
  Serial.println(line);
  Serial.println("=== END ===");
  xSemaphoreGive(serialMutex);

  vTaskDelete(NULL);
}

void setup() {
  //Run setup above every application task so nothing starts before everything is ready.
  vTaskPrioritySet(NULL, 7);

  Serial.begin(115200);
  delay(200);
  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, LOW);
  analogReadResolution(12);
  noTone(BUZZER_PIN);  //creates Arduino's toneTask now, not during the first alarm

  //A mutex is a lock that lets only one task use a shared resource (Serial) at a time.
  serialMutex = xSemaphoreCreateMutex();
  txDoneSemaphore = xSemaphoreCreateBinary();
  FIFOQueue = xQueueCreate(20, sizeof(Message));
  urgentQueue = xQueueCreate(20, sizeof(Message));
  routineQueue = xQueueCreate(20, sizeof(Message));
  receiveQueue = xQueueCreate(20, sizeof(Message));
  logQueue = xQueueCreate(128, sizeof(TraceRecord));

  const esp_timer_create_args_t timerArgs = {
    .callback = &onTransmissionDone,
    .arg = NULL,
    .dispatch_method = ESP_TIMER_TASK,
    .name = "linkTx",
    .skip_unhandled_events = false,
  };
  esp_timer_create(&timerArgs, &txTimer);

  measureInitialCPUTime();

  Serial.printf("START,policy=%s,stress=%d,run_ms=%lu,tick_hz=%lu,1_tick_ms=%.3f,iterations_per_ms=%lu,urgent_deadline_ms=%lu\n",
                POLICY_URGENT_FIRST ? "URGENT_FIRST" : "FIFO", STRESS_TEST, (unsigned long)RUN_DURATION_MS,
                (unsigned long)configTICK_RATE_HZ, 1000.0 / configTICK_RATE_HZ,
                (unsigned long)iterationPerMiliSeconds, (unsigned long)(URGENT_DEADLINE_US / 1000));
  Serial.println("JOB,task,job_id,release_ms,start_ms,finish_ms,start_delay_ms,response_ms,deadline_ms,result");
  Serial.println("MSG,msg_id,class,job_id,probe,temp_c,event_ms,link_start_ms,link_end_ms,rx_start_ms,rx_finish_ms,e2e_ms,deadline_ms,result,action");
  Serial.flush();

  //Wait until the tick count changes, so every release is anchored to a tick edge.
  TickType_t currentTick = xTaskGetTickCount();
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

void loop() {
  //Never runs: setup() deletes the Arduino loop task.
}

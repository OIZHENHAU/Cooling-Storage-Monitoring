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
    - Periodic task that updates the remperature record every 500 ms.
v) LoggerTask (Priority 1) 
    - Periodic task taht calculate the statistic and the status report every 1 seconds.
*/

#define URGENT_FIRST 1 //1 for urgent policy
#define LOG_MESSAGE 1
//to send burst messages to show differences in FIFO and Urgent policies
#define BURST_TEST 1 //set to 0 for normal runs

const int TEMPERATURE_PIN = 3;
const int LED_PIN = 5;
const int BUZZER_PIN = 6;

const float ALARM_ON_CONDITION = -15.0f;
const float ALARM_OFF_CONDITION = -17.0f;
const uint32_t LED_DEADLINE = 50000;

const uint32_t SENSOR_PERIOD = 100;
const uint32_t DISPLAY_PERIOD = 500;
const uint32_t LOGGER_PERIOD = 1000;
const uint32_t LOGGER_WAIT_FOR_ARRIVAL_JOB = 80;
const uint32_t LINK_TRANSMISSION_DELAY = 10;

//Estimate how much processing power or CPU time of the diaply and logger task needed
const uint32_t DISPLAY_WORK_PERIOD = 5000;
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


//Print the log message
void printMessage(const char *format, ...) {
  char buffer_array[256];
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
    uint32_t response_time = processMsgFinishTime - message.eventTime;

    //Print the switch off statement after the completion time.
    if (switchedOff) {
      printMessage("The message with id : %lu has cuase the LED and buzzer to switch off.", message.id);
    }

    //Fianlly we log the response tiem of the task (Completion Time - Release Tiem)
    if (message.type == URGENT) {
      printMessage("ALARM ON with message id = %lu with event time = %lu, link start time = %lu, link end time = %lu, start time = %lu, completion time = %lu, and response time = %.2f ms and it %s the deadline (50 ms).",
                    message.id, message.eventTime, message.linkStartTime,
                    message.linkEndTime, processMsgStartTime, processMsgFinishTime, 
                    response_time /1000.0, response_time <= LED_DEADLINE ? "MET" : "MISS");

    } else {
      printMessage("ALARM receive a routine message id = %lu with event time = %lu, link start time = %lu, link end time = %lu, start time = %lu, compeltion time = %lu, and the response time = %.2f ms.", 
                    message.id, message.eventTime, message.linkStartTime, message.linkEndTime,
                    processMsgStartTime, processMsgFinishTime, response_time / 1000.0);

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

        initialTemperature = burstMsg.temperature;
        sendMessageToLink(burstMsg);
        sentBurst[i] = burstMsg;

        // printMessage("Sensor BURST msg id = %lu, offset = %lu ms, event time = %lu, temp = %.1f, type = %s",
        //              burstMsg.id, BURST[i].offsetMs, burstMsg.eventTime,
        //              burstMsg.temperature, burstMsg.type == URGENT ? "URGENT" : "ROUTINE");
      }

      for (size_t i = 0; i < BURST_COUNT; i++) {
        printMessage("Sensor BURST msg id = %lu, offset = %lu ms, event time = %lu, temp = %.1f, type = %s",
                     sentBurst[i].id, BURST[i].offsetMs, sentBurst[i].eventTime,
                     sentBurst[i].temperature, sentBurst[i].type == URGENT ? "URGENT" : "ROUTINE");
      }

      jobNumber++;
      vTaskDelayUntil(&lastReleaseTick, pdMS_TO_TICKS(SENSOR_PERIOD));
      continue;
    }
#endif
    //normal periodic sensing
    float currentTemperature = readAndConvertTemperature();
    uint32_t jobReleaseTime = jobNumber * SENSOR_PERIOD;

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

    sendMessageToLink(currentMessage);

    uint32_t completion_time = micros();

    printMessage("Sensor receive a job with id = %lu, Event Time = %lu, Release time = %lu, Start Time = %lu, Completion Time = %lu, temperature of %.1f and is currently %s", 
                  currentMessage.id, currentMessage.eventTime, release_time, start_time, completion_time, currentTemperature, 
                  currentMessage.type == URGENT ? "URGENT" : "ROUTINE");
    
    jobNumber++;
    vTaskDelayUntil(&lastReleaseTick, pdMS_TO_TICKS(SENSOR_PERIOD));

  }
}

//Periodic task that updates the remperature record every 500 ms.
void DisplayTask(void *) {
  TickType_t lastReleaseTick = startingTick;
  uint32_t jobNumber = 0;

  for (;;) {
    uint32_t release_time = systemStartTime + jobNumber * DISPLAY_PERIOD * 1000;
    uint32_t start_time = micros();
    performCPUWork(DISPLAY_WORK_PERIOD);
    float currentTemperature = initialTemperature;
    uint32_t completion_time = micros();

    printMessage("Display task receive a message with id = %lu, Release Time = %lu, Start Time = %lu, Completion Time = %lu, and the current temperature is %.1f.",
                  jobNumber, release_time, start_time, completion_time, currentTemperature);
    
    jobNumber++;
    vTaskDelayUntil(&lastReleaseTick, pdMS_TO_TICKS(DISPLAY_PERIOD));

  }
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

    printMessage("LOGGER receive a job with id = %lu, Release Time = %lu, Start Time = %lu, Completion Time = %lu.",
                  jobNumber, release_time, start_time, completion_time);
    
    printMessage("The new value for the minimum temperature is %.1f, maximum temperature is %.1f, and the average temperature is %.1f.",
                  minTemperature, maxTemperature, averageTemperature);
    
    jobNumber += 1;
    vTaskDelayUntil(&lastReleaseTick, pdMS_TO_TICKS(LOGGER_PERIOD));
  }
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

  Serial.printf("Program START with tick rate of % lu Hz, which is one tick for every %.3f ms, policy = %s, %lu of iteration per milliseconds, deadline = %lu.\n",
                configTICK_RATE_HZ, 1000.0 / configTICK_RATE_HZ, 
                URGENT_FIRST ? "URGENT FIRST" : "FIFO",
                iterationPerMiliSeconds, LED_DEADLINE);

  TickType_t currentTick = xTaskGetTickCount();

  //Wait unitl the current tick haas change
  while (currentTick == xTaskGetTickCount()) {

  }

  startingTick = xTaskGetTickCount();
  systemStartTime = micros();

  xTaskCreate(AlarmTask, "AlarmTask", 4096, NULL, 5, NULL);
  xTaskCreate(LinkTask, "LinkTask", 4096, NULL, 4, &linkHandle);
  xTaskCreate(SensorTask, "SensorTask", 4096, NULL, 3, NULL);
  xTaskCreate(DisplayTask, "DisplayTask", 4096, NULL, 2, NULL);
  xTaskCreate(LoggerTask, "LoggerTask", 4096, NULL, 1, NULL);

  vTaskDelete(NULL);

}

void loop() {
  //delay(10);
}

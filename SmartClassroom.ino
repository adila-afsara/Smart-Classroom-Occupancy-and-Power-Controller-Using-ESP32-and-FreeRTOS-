/*
  SMART CLASSROOM OCCUPANCY AND POWER CONTROLLER
  ESP32 + FreeRTOS

  Original hardware assumptions retained:
    SENSOR_A = GPIO 25 (active LOW)
    SENSOR_B = GPIO 26 (active LOW)
    GREEN_LED = GPIO 4 (change to GPIO 2 if that is where your LED is wired)

  Serial commands (115200 baud):
    M = demonstrate mutex locking for 5 seconds
    P = demonstrate preemptive scheduling on Core 1
    E = simulate an ENTRY event (software test)
    X = simulate an EXIT event (software test)
    ? = show command help

  Physical sensor sequence:
    A then B = ENTRY
    B then A = EXIT

  IMPORTANT:
    - The mutex demonstration intentionally holds a mutex for 5 seconds.
      This is only for classroom demonstration, not normal production code.
    - HighPriorityTask and LowPriorityTask are pinned to the same ESP32 core
      so that their priority-based preemption can be observed.
    - The Serial Monitor / Python dashboard is the visualization output.
*/

#include <Arduino.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "driver/gpio.h"

// ============================================================
// 1. PIN CONFIGURATION
// ============================================================

#define SENSOR_A       25
#define SENSOR_B       26
#define GREEN_LED      4   // Change to 2 if your green LED is connected to GPIO 2

#define SENSOR_ACTIVE_LEVEL  LOW
#define SENSOR_CLEAR_LEVEL   HIGH

// ============================================================
// 2. QUEUE / LOG CONFIGURATION
// ============================================================

#define SENSOR_QUEUE_LENGTH       20
#define MOVEMENT_QUEUE_LENGTH     10
#define LOG_QUEUE_LENGTH          24
#define LOG_TEXT_LENGTH           512

#define SENSOR_SEQUENCE_TIMEOUT_MS 1500
#define SENSOR_CLEAR_TIME_MS       200
#define MUTEX_DEMO_HOLD_MS         5000

// ============================================================
// 3. EVENT STRUCTURES
// ============================================================

struct SensorSignal {
  uint8_t sensor;       // 1 = Sensor A, 2 = Sensor B
  uint8_t level;        // LOW = detected, HIGH = clear
  TickType_t tick;
};

enum MovementEvent : uint8_t {
  ENTRY_EVENT = 1,
  EXIT_EVENT  = 2
};

struct MovementMessage {
  MovementEvent event;
  uint8_t source;       // 0 = physical IR sensors, 1 = serial/PC simulation
};

struct LogItem {
  char text[LOG_TEXT_LENGTH];
};

// Scheduling completion messages
#define HIGH_TASK_DONE 1
#define LOW_TASK_DONE  2

// ============================================================
// 4. FREERTOS OBJECTS
// ============================================================

QueueHandle_t sensorQueue = nullptr;
QueueHandle_t movementQueue = nullptr;
QueueHandle_t logQueue = nullptr;
QueueHandle_t mutexDemoQueue = nullptr;
QueueHandle_t scheduleRequestQueue = nullptr;
QueueHandle_t highStartQueue = nullptr;
QueueHandle_t scheduleDoneQueue = nullptr;

SemaphoreHandle_t occupancyMutex = nullptr;

TaskHandle_t sensorTaskHandle = nullptr;
TaskHandle_t occupancyTaskHandle = nullptr;
TaskHandle_t ledTaskHandle = nullptr;
TaskHandle_t monitorTaskHandle = nullptr;
TaskHandle_t mutexDemoTaskHandle = nullptr;
TaskHandle_t lowPriorityTaskHandle = nullptr;
TaskHandle_t highPriorityTaskHandle = nullptr;

// Shared occupancy data: access ONLY while holding occupancyMutex.
int occupancyCount = 0;

// Demonstration/status flags.
volatile bool mutexDemoActive = false;
volatile bool highTaskFinished = false;
volatile uint32_t droppedSensorEvents = 0;

// ============================================================
// 5. SERIAL LOGGING TASK
// ============================================================
// Only LogTask writes to Serial. Other tasks put complete messages
// into logQueue so messages do not get mixed together.

void queueLog(const char *format, ...) {
  if (logQueue == nullptr) return;

  LogItem item;
  va_list args;
  va_start(args, format);
  vsnprintf(item.text, sizeof(item.text), format, args);
  va_end(args);

  // Do not block an important task just because the log queue is full.
  xQueueSend(logQueue, &item, 0);
}

void LogTask(void *parameter) {
  LogItem item;

  while (true) {
    if (xQueueReceive(logQueue, &item, portMAX_DELAY) == pdTRUE) {
      Serial.println(item.text);
    }
  }
}

// ============================================================
// 6. HARDWARE INTERRUPTS
// ============================================================
// Keep ISRs short: capture the pin event and put it into sensorQueue.
// Do not print to Serial from an ISR.

void IRAM_ATTR sensorA_ISR() {
  BaseType_t higherPriorityTaskWoken = pdFALSE;

  SensorSignal signal;
  signal.sensor = 1;
  signal.level = gpio_get_level((gpio_num_t)SENSOR_A);
  signal.tick = xTaskGetTickCountFromISR();

  if (sensorQueue != nullptr) {
    if (xQueueSendFromISR(sensorQueue, &signal, &higherPriorityTaskWoken) != pdTRUE) {
      droppedSensorEvents++;
    }
  }

  if (higherPriorityTaskWoken == pdTRUE) {
    portYIELD_FROM_ISR();
  }
}

void IRAM_ATTR sensorB_ISR() {
  BaseType_t higherPriorityTaskWoken = pdFALSE;

  SensorSignal signal;
  signal.sensor = 2;
  signal.level = gpio_get_level((gpio_num_t)SENSOR_B);
  signal.tick = xTaskGetTickCountFromISR();

  if (sensorQueue != nullptr) {
    if (xQueueSendFromISR(sensorQueue, &signal, &higherPriorityTaskWoken) != pdTRUE) {
      droppedSensorEvents++;
    }
  }

  if (higherPriorityTaskWoken == pdTRUE) {
    portYIELD_FROM_ISR();
  }
}

// ============================================================
// 7. MOVEMENT EVENT HELPER
// ============================================================

bool sendMovementEvent(MovementEvent event, uint8_t source) {
  if (movementQueue == nullptr) return false;

  MovementMessage message;
  message.event = event;
  message.source = source;

  return (xQueueSend(movementQueue, &message, pdMS_TO_TICKS(100)) == pdTRUE);
}

// ============================================================
// 8. SENSOR TASK
// ============================================================
// A then B = ENTRY. B then A = EXIT.
// After a valid sequence, both sensors must clear for 200 ms before
// another person can be counted.

void SensorTask(void *parameter) {
  SensorSignal signal;

  uint8_t stateA = digitalRead(SENSOR_A);
  uint8_t stateB = digitalRead(SENSOR_B);

  uint8_t firstSensor = 0;
  TickType_t firstTime = 0;
  TickType_t clearSince = 0;
  bool waitingForClear = false;

  const TickType_t sequenceTimeout = pdMS_TO_TICKS(SENSOR_SEQUENCE_TIMEOUT_MS);
  const TickType_t clearTimeRequired = pdMS_TO_TICKS(SENSOR_CLEAR_TIME_MS);

  queueLog("[TASK] SensorTask started | priority=4");

  while (true) {
    if (xQueueReceive(sensorQueue, &signal, pdMS_TO_TICKS(20)) == pdTRUE) {

      if (signal.sensor == 1) stateA = signal.level;
      if (signal.sensor == 2) stateB = signal.level;

      queueLog("[INTERRUPT -> sensorQueue] Sensor %s: %s",
               signal.sensor == 1 ? "A" : "B",
               signal.level == SENSOR_ACTIVE_LEVEL ? "DETECTED" : "CLEAR");

      // Find the first sensor activated.
      if (!waitingForClear && firstSensor == 0) {
        if (signal.level == SENSOR_ACTIVE_LEVEL) {
          firstSensor = signal.sensor;
          firstTime = xTaskGetTickCount();
          queueLog("[SENSOR] First sensor in sequence: %s",
                   firstSensor == 1 ? "A" : "B");
        }
      }
      // A followed by B = ENTRY.
      else if (!waitingForClear && firstSensor == 1 &&
               signal.sensor == 2 && signal.level == SENSOR_ACTIVE_LEVEL) {

        if (sendMovementEvent(ENTRY_EVENT, 0)) {
          queueLog("[QUEUE] ENTRY event sent to movementQueue");
        } else {
          queueLog("[QUEUE ERROR] Could not send ENTRY event");
        }

        firstSensor = 0;
        waitingForClear = true;
        clearSince = 0;
      }
      // B followed by A = EXIT.
      else if (!waitingForClear && firstSensor == 2 &&
               signal.sensor == 1 && signal.level == SENSOR_ACTIVE_LEVEL) {

        if (sendMovementEvent(EXIT_EVENT, 0)) {
          queueLog("[QUEUE] EXIT event sent to movementQueue");
        } else {
          queueLog("[QUEUE ERROR] Could not send EXIT event");
        }

        firstSensor = 0;
        waitingForClear = true;
        clearSince = 0;
      }
    }

    TickType_t now = xTaskGetTickCount();

    // Cancel an incomplete crossing.
    if (firstSensor != 0 && (now - firstTime) > sequenceTimeout) {
      queueLog("[SENSOR] Incomplete crossing timed out; no student counted");
      firstSensor = 0;
    }

    // Wait until both sensors are clear before accepting another crossing.
    if (waitingForClear) {
      if (stateA == SENSOR_CLEAR_LEVEL && stateB == SENSOR_CLEAR_LEVEL) {
        if (clearSince == 0) clearSince = now;

        if ((now - clearSince) >= clearTimeRequired) {
          waitingForClear = false;
          clearSince = 0;
          queueLog("[SENSOR] Entrance ready for next student");
        }
      } else {
        clearSince = 0;
      }
    }
  }
}

// ============================================================
// 9. STUDENT MOVEMENT VISUALIZATION
// ============================================================

void showStudentMovement(MovementEvent event, int newCount, uint8_t source) {
  const char *sourceText = source == 0 ? "PHYSICAL IR SENSORS" : "PC / SERIAL TEST";

  if (event == ENTRY_EVENT) {
    queueLog("\n+--------------------------------------------------+\n"
             "|                 STUDENT ENTRY                   |\n"
             "+--------------------------------------------------+\n"
             "|  SENSOR A       SENSOR B         CLASSROOM       |\n"
             "|    [A]   [S] ---> [B]  -------->  [ROOM]         |\n"
             "|          STUDENT MOVED INSIDE                    |\n"
             "+--------------------------------------------------+\n"
             "[STUDENT] ENTRY | source=%s | occupancy=%d",
             sourceText, newCount);
  } else {
    queueLog("\n+--------------------------------------------------+\n"
             "|                  STUDENT EXIT                    |\n"
             "+--------------------------------------------------+\n"
             "|  CLASSROOM        SENSOR B       SENSOR A        |\n"
             "|  [ROOM]  ------>   [B]  <--- [S]  [A]            |\n"
             "|          STUDENT MOVED OUTSIDE                   |\n"
             "+--------------------------------------------------+\n"
             "[STUDENT] EXIT | source=%s | occupancy=%d",
             sourceText, newCount);
  }

  queueLog("EVT,%s,%d,%s",
           event == ENTRY_EVENT ? "ENTRY" : "EXIT",
           newCount,
           source == 0 ? "PHYSICAL" : "SIMULATED");
}

// ============================================================
// 10. OCCUPANCY TASK — MUTEX-PROTECTED SHARED VARIABLE
// ============================================================

void OccupancyTask(void *parameter) {
  MovementMessage message;
  queueLog("[TASK] OccupancyTask started | priority=3");

  while (true) {
    if (xQueueReceive(movementQueue, &message, portMAX_DELAY) == pdTRUE) {

      queueLog("[QUEUE] OccupancyTask received %s event",
               message.event == ENTRY_EVENT ? "ENTRY" : "EXIT");
      queueLog("[MUTEX] OccupancyTask REQUESTING occupancyMutex");
      queueLog("MUTEX,REQUEST,OccupancyTask,0");

      TickType_t waitStart = xTaskGetTickCount();

      // If another task owns the mutex, OccupancyTask blocks here.
      if (xSemaphoreTake(occupancyMutex, portMAX_DELAY) == pdTRUE) {
        uint32_t waitMs = (uint32_t)((xTaskGetTickCount() - waitStart) * portTICK_PERIOD_MS);

        queueLog("[MUTEX] OccupancyTask ACQUIRED lock | wait=%lu ms",
                 (unsigned long)waitMs);
        queueLog("MUTEX,ACQUIRED,OccupancyTask,%lu", (unsigned long)waitMs);

        if (message.event == ENTRY_EVENT) {
          occupancyCount++;
        } else if (message.event == EXIT_EVENT) {
          if (occupancyCount > 0) occupancyCount--;
        }

        int newCount = occupancyCount;

        // Release the mutex immediately after the shared data update.
        xSemaphoreGive(occupancyMutex);

        queueLog("[MUTEX] OccupancyTask RELEASED occupancyMutex");
        queueLog("[OCCUPANCY] Updated shared counter = %d", newCount);

        showStudentMovement(message.event, newCount, message.source);
      }
    }
  }
}

// ============================================================
// 11. LED TASK
// ============================================================

void LEDTask(void *parameter) {
  int localOccupancy = 0;
  bool ledOn = false;
  bool waitingMessageShown = false;

  queueLog("[TASK] LEDTask started | priority=2");

  while (true) {
    if (mutexDemoActive && !waitingMessageShown) {
      queueLog("[MUTEX] LEDTask REQUESTING occupancyMutex; may block");
      waitingMessageShown = true;
    }

    if (xSemaphoreTake(occupancyMutex, portMAX_DELAY) == pdTRUE) {
      if (waitingMessageShown) {
        queueLog("[MUTEX] LEDTask ACQUIRED occupancyMutex after waiting");
        waitingMessageShown = false;
      }

      localOccupancy = occupancyCount;
      xSemaphoreGive(occupancyMutex);

      bool newLedState = (localOccupancy > 0);
      digitalWrite(GREEN_LED, newLedState ? HIGH : LOW);

      if (newLedState != ledOn) {
        ledOn = newLedState;
        queueLog("[LED] Green classroom LED %s | occupancy=%d",
                 ledOn ? "ON" : "OFF", localOccupancy);
      }
    }

    vTaskDelay(pdMS_TO_TICKS(150));
  }
}

// ============================================================
// 12. MONITOR TASK — SERIAL CLASSROOM DASHBOARD
// ============================================================

void buildStudentIcons(int count, char *buffer, size_t bufferSize) {
  if (count <= 0) {
    snprintf(buffer, bufferSize, "[ EMPTY CLASSROOM ]");
    return;
  }

  size_t used = 0;
  int shown = count > 10 ? 10 : count;

  for (int i = 0; i < shown; i++) {
    int written = snprintf(buffer + used, bufferSize - used, "[S] ");
    if (written < 0 || (size_t)written >= bufferSize - used) break;
    used += (size_t)written;
  }

  if (count > 10 && used < bufferSize) {
    snprintf(buffer + used, bufferSize - used, "+%d", count - 10);
  }
}

void MonitorTask(void *parameter) {
  int lastKnownOccupancy = 0;
  bool lockWaitReported = false;

  queueLog("[TASK] MonitorTask started | priority=1");

  while (true) {
    // A short timeout lets the monitor continue showing that the data
    // is protected, rather than freezing for the full mutex demo.
    if (xSemaphoreTake(occupancyMutex, pdMS_TO_TICKS(60)) == pdTRUE) {
      lastKnownOccupancy = occupancyCount;
      xSemaphoreGive(occupancyMutex);
      lockWaitReported = false;
    } else {
      if (!lockWaitReported) {
        queueLog("[MONITOR] Occupancy data is LOCKED by another task; showing last safe snapshot");
        lockWaitReported = true;
      }
    }

    bool lightOn = (lastKnownOccupancy > 0);
    char students[96];
    char dashboard[LOG_TEXT_LENGTH];
    buildStudentIcons(lastKnownOccupancy, students, sizeof(students));

    snprintf(dashboard, sizeof(dashboard),
             "\n+--------------------------------------------------+\n"
             "|          SMART CLASSROOM - FreeRTOS              |\n"
             "+--------------------------------------------------+\n"
             "| Occupancy: %-4d              Light: %-4s          |\n"
             "| Students: %-36.36s |\n"
             "| Mutex: %-12s                                |\n"
             "| Sensor queue: %2u/%-2u  Movement queue: %2u/%-2u   |\n"
             "| Dropped sensor events: %-5lu                      |\n"
             "+--------------------------------------------------+",
             lastKnownOccupancy,
             lightOn ? "ON" : "OFF",
             students,
             mutexDemoActive ? "LOCKED" : "AVAILABLE",
             (unsigned)uxQueueMessagesWaiting(sensorQueue), SENSOR_QUEUE_LENGTH,
             (unsigned)uxQueueMessagesWaiting(movementQueue), MOVEMENT_QUEUE_LENGTH,
             (unsigned long)droppedSensorEvents);

    queueLog("%s", dashboard);

    // Retain the original 3-field machine-readable line for simple
    // Python serial visualizers: DASH,occupancy,ON/OFF
    queueLog("DASH,%d,%s", lastKnownOccupancy, lightOn ? "ON" : "OFF");

    queueLog("STATE,%d,%s,%u,%u,%lu",
             mutexDemoActive ? 1 : 0,
             mutexDemoActive ? "MutexDemoTask" : "NONE",
             (unsigned)uxQueueMessagesWaiting(sensorQueue),
             (unsigned)uxQueueMessagesWaiting(movementQueue),
             (unsigned long)droppedSensorEvents);

    vTaskDelay(pdMS_TO_TICKS(2000));
  }
}

// ============================================================
// 13. MUTEX DEMONSTRATION TASK
// ============================================================
// Type M in Serial Monitor or click the PC dashboard button.
// The task takes the SAME occupancyMutex used by OccupancyTask,
// LEDTask and MonitorTask, then intentionally holds it for 5 seconds.

void MutexDemoTask(void *parameter) {
  uint8_t request;
  queueLog("[TASK] MutexDemoTask started | base priority=1");

  while (true) {
    if (xQueueReceive(mutexDemoQueue, &request, portMAX_DELAY) == pdTRUE) {
      queueLog("\n[MUTEX DEMO] Request received. Trying to acquire occupancyMutex...");

      if (xSemaphoreTake(occupancyMutex, portMAX_DELAY) == pdTRUE) {
        mutexDemoActive = true;

        queueLog("[MUTEX] LOCKED by MutexDemoTask for 5 seconds");
        queueLog("MUTEX,LOCKED,MutexDemoTask,%u", (unsigned)uxTaskPriorityGet(NULL));
        queueLog("[MUTEX] Now trigger a real sensor entry OR send E from the PC.");
        queueLog("[MUTEX] OccupancyTask / LEDTask / MonitorTask will wait for this lock.");

        for (int remaining = 5; remaining >= 1; remaining--) {
          UBaseType_t effectivePriority = uxTaskPriorityGet(NULL);
          queueLog("[MUTEX] Lock owner=MutexDemoTask | remaining=%d sec | effective priority=%u (base=1)",
                   remaining, (unsigned)effectivePriority);
          queueLog("MUTEX,LOCKED,MutexDemoTask,%u", (unsigned)effectivePriority);
          vTaskDelay(pdMS_TO_TICKS(1000));
        }

        // Set flag before giving the mutex so waiting tasks can update status.
        mutexDemoActive = false;
        xSemaphoreGive(occupancyMutex);

        queueLog("[MUTEX] UNLOCKED by MutexDemoTask");
        queueLog("MUTEX,UNLOCKED,MutexDemoTask,1");
        queueLog("[MUTEX DEMO] Waiting tasks can now acquire the shared resource.");
      }
    }
  }
}

// ============================================================
// 14. PREEMPTIVE SCHEDULING DEMONSTRATION
// ============================================================
// Both demo tasks are pinned to Core 1.
// LowPriorityTask = priority 1
// HighPriorityTask = priority 4
// HighPriorityTask becomes READY after 1 second and preempts LowPriorityTask.

void LowPriorityTask(void *parameter) {
  queueLog("[TASK] LowPriorityTask created | priority=1 | Core 1");

  while (true) {
    // Wait until the user starts the scheduling demo.
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

    highTaskFinished = false;
    queueLog("SCHED,LOW_START,LowPriorityTask,1,1");
    queueLog("[SCHED] LowPriorityTask STARTED | priority=1 | Core=1");

    TickType_t startTime = xTaskGetTickCount();
    TickType_t lastReport = startTime;
    bool resumeMessageShown = false;
    volatile uint32_t calculation = 0;

    // Low-priority work runs for about 4 seconds.
    while ((xTaskGetTickCount() - startTime) < pdMS_TO_TICKS(4000)) {
      // A bounded CPU workload. One-tick delay keeps the idle task/watchdog healthy.
      for (uint32_t i = 0; i < 12000; i++) {
        calculation += i;
      }

      TickType_t now = xTaskGetTickCount();

      if (highTaskFinished && !resumeMessageShown) {
        queueLog("[SCHED] LowPriorityTask RESUMED after HighPriorityTask finished");
        queueLog("SCHED,LOW_RESUME,LowPriorityTask,1,1");
        resumeMessageShown = true;
      }

      if ((now - lastReport) >= pdMS_TO_TICKS(500)) {
        uint32_t elapsedMs = (uint32_t)((now - startTime) * portTICK_PERIOD_MS);
        uint32_t progress = (elapsedMs * 100UL) / 4000UL;
        if (progress > 100) progress = 100;
        queueLog("[SCHED] LowPriorityTask progress=%lu%% | priority=1 | Core=1",
                 (unsigned long)progress);
        lastReport = now;
      }

      vTaskDelay(1);
    }

    queueLog("[SCHED] LowPriorityTask FINISHED | priority=1 | Core=1");
    queueLog("SCHED,LOW_DONE,LowPriorityTask,1,1");

    uint8_t done = LOW_TASK_DONE;
    xQueueSend(scheduleDoneQueue, &done, 0);
  }
}

void HighPriorityTask(void *parameter) {
  uint8_t startToken;
  queueLog("[TASK] HighPriorityTask created | priority=4 | Core 1");

  while (true) {
    if (xQueueReceive(highStartQueue, &startToken, portMAX_DELAY) == pdTRUE) {
      // Let LowPriorityTask run first for one second.
      vTaskDelay(pdMS_TO_TICKS(1000));

      queueLog("[SCHED] HighPriorityTask is now READY | priority=4 | Core=1");
      queueLog("[SCHED] PREEMPTION: priority 4 task takes CPU from priority 1 task");
      queueLog("SCHED,PREEMPT,HighPriorityTask,4,1");

      TickType_t highStart = xTaskGetTickCount();
      volatile uint32_t calculation = 0;

      // Short, bounded CPU burst. It is intentionally higher priority.
      while ((xTaskGetTickCount() - highStart) < pdMS_TO_TICKS(400)) {
        for (uint32_t i = 0; i < 30000; i++) {
          calculation += i;
        }
      }

      highTaskFinished = true;
      queueLog("[SCHED] HighPriorityTask FINISHED | priority=4 | Core=1");
      queueLog("SCHED,HIGH_DONE,HighPriorityTask,4,1");

      uint8_t done = HIGH_TASK_DONE;
      xQueueSend(scheduleDoneQueue, &done, 0);
    }
  }
}

void SchedulingControllerTask(void *parameter) {
  uint8_t request;
  queueLog("[TASK] SchedulingControllerTask started | priority=2");

  while (true) {
    if (xQueueReceive(scheduleRequestQueue, &request, portMAX_DELAY) == pdTRUE) {
      queueLog("\n[SCHED DEMO] Starting same-core priority demonstration...");
      queueLog("[SCHED] LowPriorityTask: priority 1 | HighPriorityTask: priority 4 | Core 1");

      highTaskFinished = false;
      xTaskNotifyGive(lowPriorityTaskHandle);
      xQueueSend(highStartQueue, &request, 0);

      bool highDone = false;
      bool lowDone = false;

      while (!highDone || !lowDone) {
        uint8_t done;
        if (xQueueReceive(scheduleDoneQueue, &done, portMAX_DELAY) == pdTRUE) {
          if (done == HIGH_TASK_DONE) highDone = true;
          if (done == LOW_TASK_DONE) lowDone = true;
        }
      }

      queueLog("[SCHED DEMO] Complete. High-priority task ran first when it became READY; low-priority task then completed.");
    }
  }
}

// ============================================================
// 15. SERIAL COMMAND TASK
// ============================================================

void printHelp() {
  queueLog("\n================ SERIAL COMMANDS ================\n"
           "M = Mutex lock demo (5 seconds)\n"
           "P = Preemptive scheduling demo (priority 4 vs 1)\n"
           "E = Simulate one student ENTRY\n"
           "X = Simulate one student EXIT\n"
           "? = Show this help\n"
           "Physical sensors also work: A->B ENTRY, B->A EXIT\n"
           "=================================================");
}

void CommandTask(void *parameter) {
  queueLog("[TASK] CommandTask started | priority=3");
  printHelp();

  while (true) {
    while (Serial.available() > 0) {
      char command = (char)Serial.read();
      if (command == '\r' || command == '\n' || command == ' ' || command == '\t') {
        continue;
      }

      if (command >= 'a' && command <= 'z') command -= 32;

      switch (command) {
        case 'M': {
          uint8_t request = 1;
          if (xQueueSend(mutexDemoQueue, &request, 0) == pdTRUE) {
            queueLog("[PC COMMAND] Mutex demonstration requested");
          } else {
            queueLog("[PC COMMAND] Mutex demo queue is busy; try again shortly");
          }
          break;
        }

        case 'P': {
          uint8_t request = 1;
          if (xQueueSend(scheduleRequestQueue, &request, 0) == pdTRUE) {
            queueLog("[PC COMMAND] Scheduling demonstration requested");
          } else {
            queueLog("[PC COMMAND] Scheduling demo is already queued/running");
          }
          break;
        }

        case 'E':
          if (sendMovementEvent(ENTRY_EVENT, 1)) {
            queueLog("[PC COMMAND] Simulated ENTRY event placed in movementQueue");
          } else {
            queueLog("[PC COMMAND] Could not queue simulated ENTRY");
          }
          break;

        case 'X':
          if (sendMovementEvent(EXIT_EVENT, 1)) {
            queueLog("[PC COMMAND] Simulated EXIT event placed in movementQueue");
          } else {
            queueLog("[PC COMMAND] Could not queue simulated EXIT");
          }
          break;

        case '?':
          printHelp();
          break;

        default:
          queueLog("[PC COMMAND] Unknown command '%c'. Type ? for help.", command);
          break;
      }
    }

    vTaskDelay(pdMS_TO_TICKS(20));
  }
}

// ============================================================
// 16. STARTUP PRIORITY TABLE
// ============================================================

void printPriorityTable() {
  queueLog("\n=============== FREE RTOS TASK PRIORITIES ===============\n"
           "Higher number = higher priority\n"
           "PRIORITY 4 (HIGH): SensorTask, LogTask, HighPriorityTask\n"
           "PRIORITY 3:        OccupancyTask, CommandTask\n"
           "PRIORITY 2:        LEDTask, SchedulingControllerTask\n"
           "PRIORITY 1 (LOW):  MonitorTask, MutexDemoTask, LowPriorityTask\n"
           "Scheduling comparison: HighPriorityTask (4) vs LowPriorityTask (1), both Core 1\n"
           "==========================================================");
}

// ============================================================
// 17. SETUP
// ============================================================

void setup() {
  Serial.begin(115200);
  delay(500);

  pinMode(SENSOR_A, INPUT_PULLUP);
  pinMode(SENSOR_B, INPUT_PULLUP);
  pinMode(GREEN_LED, OUTPUT);
  digitalWrite(GREEN_LED, LOW);

  // Create queues and mutex before starting tasks or attaching interrupts.
  sensorQueue = xQueueCreate(SENSOR_QUEUE_LENGTH, sizeof(SensorSignal));
  movementQueue = xQueueCreate(MOVEMENT_QUEUE_LENGTH, sizeof(MovementMessage));
  logQueue = xQueueCreate(LOG_QUEUE_LENGTH, sizeof(LogItem));
  mutexDemoQueue = xQueueCreate(2, sizeof(uint8_t));
  scheduleRequestQueue = xQueueCreate(2, sizeof(uint8_t));
  highStartQueue = xQueueCreate(2, sizeof(uint8_t));
  scheduleDoneQueue = xQueueCreate(4, sizeof(uint8_t));
  occupancyMutex = xSemaphoreCreateMutex();

  if (sensorQueue == nullptr || movementQueue == nullptr || logQueue == nullptr ||
      mutexDemoQueue == nullptr || scheduleRequestQueue == nullptr ||
      highStartQueue == nullptr || scheduleDoneQueue == nullptr ||
      occupancyMutex == nullptr) {
    Serial.println("ERROR: FreeRTOS queue/mutex creation failed. Check available heap.");
    while (true) delay(1000);
  }

  // Start LogTask first so all subsequent task messages can be displayed safely.
  BaseType_t okLog = xTaskCreatePinnedToCore(
    LogTask, "LogTask", 4096, nullptr, 4, nullptr, 0);

  if (okLog != pdPASS) {
    Serial.println("ERROR: Could not create LogTask");
    while (true) delay(1000);
  }

  delay(100);
  queueLog("\n\n====================================================\n"
           " SMART CLASSROOM OCCUPANCY & POWER CONTROLLER\n"
           " ESP32 + FREERTOS | CSE323 OPERATING SYSTEM DESIGN\n"
           "====================================================");

  // Main system tasks run on Core 0. Scheduling demo tasks are on Core 1.
  BaseType_t ok1 = xTaskCreatePinnedToCore(
    SensorTask, "SensorTask", 4096, nullptr, 4, &sensorTaskHandle, 0);

  BaseType_t ok2 = xTaskCreatePinnedToCore(
    OccupancyTask, "OccupancyTask", 4096, nullptr, 3, &occupancyTaskHandle, 0);

  BaseType_t ok3 = xTaskCreatePinnedToCore(
    LEDTask, "LEDTask", 3072, nullptr, 2, &ledTaskHandle, 0);

  BaseType_t ok4 = xTaskCreatePinnedToCore(
    MonitorTask, "MonitorTask", 4096, nullptr, 1, &monitorTaskHandle, 0);

  BaseType_t ok5 = xTaskCreatePinnedToCore(
    MutexDemoTask, "MutexDemoTask", 3072, nullptr, 1, &mutexDemoTaskHandle, 0);

  BaseType_t ok6 = xTaskCreatePinnedToCore(
    CommandTask, "CommandTask", 4096, nullptr, 3, nullptr, 0);

  BaseType_t ok7 = xTaskCreatePinnedToCore(
    LowPriorityTask, "LowPriorityTask", 3072, nullptr, 1, &lowPriorityTaskHandle, 1);

  BaseType_t ok8 = xTaskCreatePinnedToCore(
    HighPriorityTask, "HighPriorityTask", 3072, nullptr, 4, &highPriorityTaskHandle, 1);

  BaseType_t ok9 = xTaskCreatePinnedToCore(
    SchedulingControllerTask, "SchedulingControllerTask", 3072, nullptr, 2, nullptr, 0);

  if (ok1 != pdPASS || ok2 != pdPASS || ok3 != pdPASS || ok4 != pdPASS ||
      ok5 != pdPASS || ok6 != pdPASS || ok7 != pdPASS || ok8 != pdPASS ||
      ok9 != pdPASS) {
    queueLog("ERROR: One or more FreeRTOS tasks could not be created. Check heap/stack sizes.");
    while (true) vTaskDelay(pdMS_TO_TICKS(1000));
  }

  // Attach interrupts only after sensorQueue exists and SensorTask is created.
  attachInterrupt(digitalPinToInterrupt(SENSOR_A), sensorA_ISR, CHANGE);
  attachInterrupt(digitalPinToInterrupt(SENSOR_B), sensorB_ISR, CHANGE);

  printPriorityTable();
  queueLog("[SYSTEM] All tasks created successfully");
  queueLog("[SYSTEM] Hardware interrupts attached to GPIO %d and GPIO %d", SENSOR_A, SENSOR_B);
  queueLog("[SYSTEM] Green occupancy LED is connected to GPIO %d", GREEN_LED);
  queueLog("[SYSTEM] Open Serial Monitor at 115200 baud. Type M, P, E, X or ?.");
}

// ============================================================
// 18. MAIN LOOP
// ============================================================

void loop() {
  // The application is handled by FreeRTOS tasks.
  vTaskDelay(pdMS_TO_TICKS(1000));
}

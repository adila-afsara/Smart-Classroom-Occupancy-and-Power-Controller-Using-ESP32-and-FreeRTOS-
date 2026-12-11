#include <Arduino.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "driver/gpio.h"

// ==========================================
// 1. PIN CONFIGURATION
// ==========================================

#define SENSOR_A 25
#define SENSOR_B 26

#define BUILTIN_LED 2
#define EXTERNAL_LED 4

// ==========================================
// 2. EVENT DEFINITIONS
// ==========================================

struct SensorSignal {
  uint8_t sensor;
  uint8_t level;
};

enum MovementEvent {
  ENTRY_EVENT,
  EXIT_EVENT
};

// ==========================================
// 3. FREERTOS OBJECTS
// ==========================================

QueueHandle_t sensorQueue;
QueueHandle_t movementQueue;

SemaphoreHandle_t occupancyMutex;

int occupancy = 0;

// ==========================================
// 4. HARDWARE INTERRUPTS
// ==========================================

void IRAM_ATTR sensorA_ISR() {

  BaseType_t higherPriorityTaskWoken = pdFALSE;

  SensorSignal signal;
  signal.sensor = 1;
  signal.level = gpio_get_level(GPIO_NUM_25);

  if (sensorQueue != NULL) {
    xQueueSendFromISR(
      sensorQueue,
      &signal,
      &higherPriorityTaskWoken
    );
  }

  if (higherPriorityTaskWoken) {
    portYIELD_FROM_ISR();
  }
}

void IRAM_ATTR sensorB_ISR() {

  BaseType_t higherPriorityTaskWoken = pdFALSE;

  SensorSignal signal;
  signal.sensor = 2;
  signal.level = gpio_get_level(GPIO_NUM_26);

  if (sensorQueue != NULL) {
    xQueueSendFromISR(
      sensorQueue,
      &signal,
      &higherPriorityTaskWoken
    );
  }

  if (higherPriorityTaskWoken) {
    portYIELD_FROM_ISR();
  }
}

// ==========================================
// 5. SENSOR TASK
// ==========================================

void SensorTask(void *parameter) {

  SensorSignal signal;

  int stateA = digitalRead(SENSOR_A);
  int stateB = digitalRead(SENSOR_B);

  int firstSensor = 0;

  TickType_t firstTime = 0;
  TickType_t clearSince = 0;

  bool waitingForClear = false;

  const TickType_t sequenceTimeout =
    pdMS_TO_TICKS(1500);

  const TickType_t clearTimeRequired =
    pdMS_TO_TICKS(200);

  while (1) {

    if (xQueueReceive(
          sensorQueue,
          &signal,
          pdMS_TO_TICKS(20)) == pdTRUE) {

      Serial.print("[INTERRUPT EVENT] Sensor: ");
      Serial.print(signal.sensor == 1 ? "A" : "B");
      Serial.print(" | Signal: ");
      Serial.println(signal.level == LOW ? "DETECTED" : "CLEAR");

      if (signal.sensor == 1) {
        stateA = signal.level;
      }
      else if (signal.sensor == 2) {
        stateB = signal.level;
      }

      // Identify the first sensor activated
      if (!waitingForClear && firstSensor == 0) {

        if (signal.sensor == 1 && signal.level == LOW) {
          firstSensor = 1;
          firstTime = xTaskGetTickCount();
        }
        else if (signal.sensor == 2 && signal.level == LOW) {
          firstSensor = 2;
          firstTime = xTaskGetTickCount();
        }
      }

      // A followed by B = ENTRY
      else if (!waitingForClear &&
               firstSensor == 1 &&
               signal.sensor == 2 &&
               signal.level == LOW) {

        MovementEvent event = ENTRY_EVENT;

        if (xQueueSend(
              movementQueue,
              &event,
              pdMS_TO_TICKS(100)) == pdTRUE) {

          Serial.println("[QUEUE] ENTRY event sent");
        }

        firstSensor = 0;
        waitingForClear = true;
        clearSince = 0;
      }

      // B followed by A = EXIT
      else if (!waitingForClear &&
               firstSensor == 2 &&
               signal.sensor == 1 &&
               signal.level == LOW) {

        MovementEvent event = EXIT_EVENT;

        if (xQueueSend(
              movementQueue,
              &event,
              pdMS_TO_TICKS(100)) == pdTRUE) {

          Serial.println("[QUEUE] EXIT event sent");
        }

        firstSensor = 0;
        waitingForClear = true;
        clearSince = 0;
      }
    }

    TickType_t currentTime = xTaskGetTickCount();

    // Cancel incomplete crossing
    if (firstSensor != 0 &&
        currentTime - firstTime > sequenceTimeout) {

      firstSensor = 0;
      Serial.println("[SENSOR] Incomplete crossing timed out");
    }

    // Wait for both sensors to become clear
    if (waitingForClear) {

      if (stateA == HIGH && stateB == HIGH) {

        if (clearSince == 0) {
          clearSince = currentTime;
        }

        if (currentTime - clearSince >= clearTimeRequired) {
          waitingForClear = false;
          clearSince = 0;
        }

      } else {
        clearSince = 0;
      }
    }
  }
}

// ==========================================
// 6. OCCUPANCY TASK
// ==========================================

void OccupancyTask(void *parameter) {

  MovementEvent event;

  while (1) {

    if (xQueueReceive(
          movementQueue,
          &event,
          portMAX_DELAY) == pdTRUE) {

      Serial.println("[MUTEX] Occupancy Task requesting lock");

      if (xSemaphoreTake(
            occupancyMutex,
            portMAX_DELAY) == pdTRUE) {

        if (event == ENTRY_EVENT) {
          occupancy++;
        }
        else if (event == EXIT_EVENT) {
          if (occupancy > 0) {
            occupancy--;
          }
        }

        int currentOccupancy = occupancy;

        xSemaphoreGive(occupancyMutex);

        Serial.println("[MUTEX] Occupancy Task accessed shared data");
        Serial.println("[MUTEX] Occupancy Task released lock");

        Serial.println("--------------------");

        if (event == ENTRY_EVENT) {
          Serial.println("ENTRY DETECTED");
        }
        else {
          Serial.println("EXIT DETECTED");
        }

        Serial.print("Updated occupancy: ");
        Serial.println(currentOccupancy);
      }
    }
  }
}

// ==========================================
// 7. AUTOMATIC LED TASK
// ==========================================

void LEDTask(void *parameter) {

  int currentOccupancy;

  while (1) {

    if (xSemaphoreTake(
          occupancyMutex,
          portMAX_DELAY) == pdTRUE) {

      currentOccupancy = occupancy;

      xSemaphoreGive(occupancyMutex);
    }

    if (currentOccupancy > 0) {

      digitalWrite(BUILTIN_LED, HIGH);
      digitalWrite(EXTERNAL_LED, HIGH);

    } else {

      digitalWrite(BUILTIN_LED, LOW);
      digitalWrite(EXTERNAL_LED, LOW);
    }

    vTaskDelay(pdMS_TO_TICKS(100));
  }
}

// ==========================================
// 8. MONITOR TASK
// ==========================================

void MonitorTask(void *parameter) {

  int currentOccupancy;

  while (1) {

    Serial.println("[MUTEX] Monitor Task requesting lock");

    if (xSemaphoreTake(
          occupancyMutex,
          portMAX_DELAY) == pdTRUE) {

      currentOccupancy = occupancy;

      xSemaphoreGive(occupancyMutex);

      Serial.println("[MUTEX] Monitor Task accessed shared data");
      Serial.println("[MUTEX] Monitor Task released lock");
    }

    Serial.println("====================");
    Serial.println("SMART CLASSROOM");

    Serial.print("Occupancy: ");
    Serial.println(currentOccupancy);

    if (currentOccupancy > 0) {
      Serial.println("Status: OCCUPIED");
      Serial.println("Classroom Light: ON");
    } else {
      Serial.println("Status: EMPTY");
      Serial.println("Classroom Light: OFF");
    }

    Serial.println("====================");

    // Machine-readable output for Python visualizer
    Serial.print("DASH,");
    Serial.print(currentOccupancy);
    Serial.print(",");

    Serial.println(currentOccupancy > 0 ? "ON" : "OFF");

    vTaskDelay(pdMS_TO_TICKS(3000));
  }
}

// ==========================================
// 9. PREEMPTION DEMONSTRATION TASKS
// ==========================================

void LowPriorityTask(void *parameter) {

  Serial.println("[PREEMPTION] Low Priority Task STARTED");

  TickType_t startTime = xTaskGetTickCount();

  while ((xTaskGetTickCount() - startTime) <
         pdMS_TO_TICKS(6000)) {

    // Periodically yield CPU to other tasks
    vTaskDelay(pdMS_TO_TICKS(10));
  }

  Serial.println("[PREEMPTION] Low Priority Task FINISHED");

  vTaskDelete(NULL);
}


void HighPriorityTask(void *parameter) {

  // Wait before becoming ready
  vTaskDelay(pdMS_TO_TICKS(2000));

  Serial.println("[PREEMPTION] HIGH PRIORITY TASK STARTED");

  vTaskDelay(pdMS_TO_TICKS(1000));

  Serial.println("[PREEMPTION] High Priority Task FINISHED");

  vTaskDelete(NULL);
}

// ==========================================
// 10. SETUP
// ==========================================

void setup() {

  Serial.begin(115200);

  pinMode(SENSOR_A, INPUT);
  pinMode(SENSOR_B, INPUT);

  pinMode(BUILTIN_LED, OUTPUT);
  pinMode(EXTERNAL_LED, OUTPUT);

  digitalWrite(BUILTIN_LED, LOW);
  digitalWrite(EXTERNAL_LED, LOW);

  // Create queues
  sensorQueue = xQueueCreate(
    20,
    sizeof(SensorSignal)
  );

  movementQueue = xQueueCreate(
    10,
    sizeof(MovementEvent)
  );

  // Create mutex
  occupancyMutex = xSemaphoreCreateMutex();

  if (sensorQueue == NULL ||
      movementQueue == NULL ||
      occupancyMutex == NULL) {

    Serial.println("FreeRTOS object creation failed!");

    while (1) {
      vTaskDelay(pdMS_TO_TICKS(1000));
    }
  }

  Serial.println("SMART CLASSROOM SYSTEM STARTING");

  // Main project tasks

  BaseType_t task1 = xTaskCreate(
    SensorTask,
    "Sensor Task",
    4096,
    NULL,
    3,
    NULL
  );

  BaseType_t task2 = xTaskCreate(
    OccupancyTask,
    "Occupancy Task",
    4096,
    NULL,
    2,
    NULL
  );

  BaseType_t task3 = xTaskCreate(
    LEDTask,
    "LED Task",
    4096,
    NULL,
    2,
    NULL
  );

  BaseType_t task4 = xTaskCreate(
    MonitorTask,
    "Monitor Task",
    4096,
    NULL,
    1,
    NULL
  );

  // Scheduling demonstration tasks
  // Both pinned to Core 1

  BaseType_t task5 = xTaskCreatePinnedToCore(
    LowPriorityTask,
    "Low Priority Task",
    2048,
    NULL,
    1,
    NULL,
    1
  );

  BaseType_t task6 = xTaskCreatePinnedToCore(
    HighPriorityTask,
    "High Priority Task",
    2048,
    NULL,
    4,
    NULL,
    1
  );

  if (task1 != pdPASS ||
      task2 != pdPASS ||
      task3 != pdPASS ||
      task4 != pdPASS ||
      task5 != pdPASS ||
      task6 != pdPASS) {

    Serial.println("Task creation failed!");

    while (1) {
      vTaskDelay(pdMS_TO_TICKS(1000));
    }
  }

  // Attach interrupts after queues are ready

  attachInterrupt(
    digitalPinToInterrupt(SENSOR_A),
    sensorA_ISR,
    CHANGE
  );

  attachInterrupt(
    digitalPinToInterrupt(SENSOR_B),
    sensorB_ISR,
    CHANGE
  );

  Serial.println("ALL TASKS CREATED SUCCESSFULLY");
  Serial.println("HARDWARE INTERRUPTS ATTACHED");
}

// ==========================================
// 11. MAIN LOOP
// ==========================================

void loop() {

  vTaskDelay(pdMS_TO_TICKS(1000));
}


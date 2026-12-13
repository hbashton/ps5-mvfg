#ifndef BELL_TASK_H
#define BELL_TASK_H

#include <atomic>
#include <new>
#include <string>

#ifdef ESP_PLATFORM
#include <esp_pthread.h>
#include <esp_task.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/timers.h>
#elif _WIN32
#include <winsock2.h>
#else
#include <pthread.h>
#endif

#include <iostream>
#include <string>

namespace bell {
class Task {
 public:
  std::string TASK;
  int stackSize, core;
  bool runOnPSRAM;
  Task(std::string taskName, int stackSize, int priority, int core,
       bool runOnPSRAM = true) {
    this->TASK = taskName;
    this->stackSize = stackSize;
    this->core = core;
    this->runOnPSRAM = runOnPSRAM;
#ifdef ESP_PLATFORM
    this->resources = NULL;
    this->priority = CONFIG_ESP32_PTHREAD_TASK_PRIO_DEFAULT + priority;
    if (this->priority <= ESP_TASK_PRIO_MIN)
      this->priority = ESP_TASK_PRIO_MIN + 1;
#endif
  }
  virtual ~Task() = default;

  bool taskFailed() const noexcept {
    return failed.load(std::memory_order_acquire);
  }

  bool startTask() {
#ifdef ESP_PLATFORM
    if (runOnPSRAM) {
      resources = new (std::nothrow) TaskResources_t{};
      if (!resources) {
        failed.store(true, std::memory_order_release);
        return false;
      }
      resources->xStack = (StackType_t*)heap_caps_malloc(
          this->stackSize, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);        
      resources->xTaskBuffer = (StaticTask_t*)heap_caps_malloc(
          sizeof(StaticTask_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
      if (!resources->xStack || !resources->xTaskBuffer) {
        if (resources->xStack) heap_caps_free(resources->xStack);
        if (resources->xTaskBuffer) heap_caps_free(resources->xTaskBuffer);
        delete resources;
        resources = NULL;
        failed.store(true, std::memory_order_release);
        return false;
      }
      if (xTaskCreateStaticPinnedToCore(
              taskEntryFuncPSRAM, this->TASK.c_str(), this->stackSize, this,
              this->priority, resources->xStack, resources->xTaskBuffer,
              this->core) == NULL) {
        heap_caps_free(resources->xStack);
        heap_caps_free(resources->xTaskBuffer);
        delete resources;
        resources = NULL;
        failed.store(true, std::memory_order_release);
        return false;
      }
      return true;
    } else {
      printf("task on internal %s", this->TASK.c_str());
      esp_pthread_cfg_t cfg = esp_pthread_get_default_config();
      cfg.stack_size = stackSize;
      cfg.inherit_cfg = true;
      cfg.thread_name = this->TASK.c_str();
      cfg.pin_to_core = core;
      cfg.prio = this->priority;
      esp_pthread_set_cfg(&cfg);
    }
#endif
#if _WIN32
    thread = CreateThread(NULL, stackSize,
                          (LPTHREAD_START_ROUTINE)taskEntryFunc, this, 0, NULL);
    if (thread != NULL) return true;
    failed.store(true, std::memory_order_release);
    return false;
#else
    pthread_attr_t attr;
    pthread_attr_init(&attr);
#ifdef BELL_TASK_MIN_STACK
    // stackSize values are tuned for ESP32; platforms whose default thread
    // stack is small (or unknown) set a floor, e.g. for tremor's allocas
    pthread_attr_setstacksize(&attr, stackSize > BELL_TASK_MIN_STACK
                                         ? stackSize
                                         : BELL_TASK_MIN_STACK);
#endif
    int ret = pthread_create(&thread, &attr, taskEntryFunc, this);
    pthread_attr_destroy(&attr);
    if (!ret) {
        pthread_detach(thread);
        return true;
    }
    failed.store(true, std::memory_order_release);
    return false;
#endif
  }

 protected:
  virtual void runTask() = 0;

 private:
  void runTaskSafely() noexcept {
    try {
      runTask();
    } catch (...) {
      // Detached service tasks must not let allocation or parser exceptions
      // escape into pthread/FreeRTOS entry points and terminate the process.
      failed.store(true, std::memory_order_release);
    }
  }

  std::atomic<bool> failed{false};

#if _WIN32
  HANDLE thread;
#else
  pthread_t thread;
#endif
#ifdef ESP_PLATFORM
  int priority;
  struct TaskResources_t {
    StaticTask_t* xTaskBuffer;
    StackType_t* xStack;
  } *resources;  

  static void taskEntryFuncPSRAM(void* This) {
    Task* self = (Task*)This;
    TaskResources_t* resources = self->resources;
    self->runTaskSafely();

    // TCB are cleanup in IDLE task, so give it some time
    TimerHandle_t timer =
        xTimerCreate("cleanup", pdMS_TO_TICKS(5000), pdFALSE, resources,
                     [](TimerHandle_t xTimer) {
                       TaskResources_t *resources = (TaskResources_t*) pvTimerGetTimerID(xTimer);
                       if (resources->xStack) heap_caps_free(resources->xStack);                         
                       heap_caps_free(resources->xTaskBuffer);
                       delete resources;
                       xTimerDelete(xTimer, 0);
                     });
    xTimerStart(timer, portMAX_DELAY);

    vTaskDelete(NULL);
  }
#endif

  static void* taskEntryFunc(void* This) {
    ((Task*)This)->runTaskSafely();
    return NULL;
  }
};
}  // namespace bell

#endif

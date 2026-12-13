#ifndef BELL_TASK_H
#define BELL_TASK_H

#include <atomic>
#include <condition_variable>
#include <mutex>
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

  void waitTask() noexcept {
    if (finished.load(std::memory_order_acquire)) return;
    std::unique_lock<std::mutex> lock(finishMutex);
    finishCondition.wait(lock, [this] {
      return finished.load(std::memory_order_acquire);
    });
  }

  bool startTask() {
    if (!finished.exchange(false, std::memory_order_acq_rel)) return false;
    failed.store(false, std::memory_order_release);
#ifdef ESP_PLATFORM
    if (runOnPSRAM) {
      resources = new (std::nothrow) TaskResources_t{};
      if (!resources) {
        failStart();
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
        failStart();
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
        failStart();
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
    if (thread != NULL) {
      CloseHandle(thread);
      thread = NULL;
      return true;
    }
    failStart();
    return false;
#else
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0) {
      failStart();
      return false;
    }
#ifdef BELL_TASK_MIN_STACK
    // stackSize values are tuned for ESP32; platforms whose default thread
    // stack is small (or unknown) set a floor, e.g. for tremor's allocas
    if (pthread_attr_setstacksize(&attr, stackSize > BELL_TASK_MIN_STACK
                                              ? stackSize
                                              : BELL_TASK_MIN_STACK) != 0) {
      pthread_attr_destroy(&attr);
      failStart();
      return false;
    }
#endif
    if (pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED) != 0) {
      pthread_attr_destroy(&attr);
      failStart();
      return false;
    }
    int ret = pthread_create(&thread, &attr, taskEntryFunc, this);
    pthread_attr_destroy(&attr);
    if (!ret) return true;
    failStart();
    return false;
#endif
  }

 protected:
  virtual void runTask() = 0;
  virtual void onTaskFailure() noexcept {}

 private:
  void failStart() noexcept {
    failed.store(true, std::memory_order_release);
    finishTask();
  }

  void finishTask() noexcept {
    {
      // Pair the predicate update with waitTask's mutex so a notify cannot be
      // lost between its predicate check and sleeping.
      std::lock_guard<std::mutex> lock(finishMutex);
      finished.store(true, std::memory_order_release);
    }
    finishCondition.notify_all();
  }

  void runTaskSafely() noexcept {
    try {
      runTask();
    } catch (...) {
      // Detached service tasks must not let allocation or parser exceptions
      // escape into pthread/FreeRTOS entry points and terminate the process.
      failed.store(true, std::memory_order_release);
      onTaskFailure();
    }
  }

  std::atomic<bool> failed{false};
  std::atomic<bool> finished{true};
  std::mutex finishMutex;
  std::condition_variable finishCondition;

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
    self->finishTask();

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
    // If the timer queue cannot accept cleanup without waiting, keep the
    // allocation rather than blocking task shutdown or freeing a stack that
    // the idle task may still be reclaiming.
    if (timer != NULL && xTimerStart(timer, 0) != pdPASS) {
      xTimerDelete(timer, 0);
    }

    vTaskDelete(NULL);
  }
#endif

  static void* taskEntryFunc(void* This) {
    Task* self = (Task*)This;
    self->runTaskSafely();
    self->finishTask();
    return NULL;
  }
};
}  // namespace bell

#endif

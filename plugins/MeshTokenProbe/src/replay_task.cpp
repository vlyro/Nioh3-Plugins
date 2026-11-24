#include "replay_task.h"

#include <condition_variable>
#include <deque>
#include <exception>
#include <memory>
#include <mutex>

namespace {

struct ReplayTask {
  std::function<void()> function;
  std::mutex mutex;
  std::condition_variable completed;
  bool done = false;
  std::exception_ptr error;
};

std::mutex g_queueMutex;
std::deque<std::shared_ptr<ReplayTask>> g_queue;
std::atomic<bool> g_hasTasks{false};
std::atomic<DWORD> g_replayThread{0};

}  // namespace

bool IsReplayThread() {
  const DWORD thread = g_replayThread.load(std::memory_order_acquire);
  return thread != 0 && thread == GetCurrentThreadId();
}

void ProcessReplayTasks() {
  g_replayThread.store(GetCurrentThreadId(), std::memory_order_release);
  if (!g_hasTasks.load(std::memory_order_acquire)) return;

  std::deque<std::shared_ptr<ReplayTask>> tasks;
  {
    std::lock_guard lock(g_queueMutex);
    tasks.swap(g_queue);
    g_hasTasks.store(!g_queue.empty(), std::memory_order_release);
  }

  for (const auto& task : tasks) {
    try {
      task->function();
    } catch (...) {
      task->error = std::current_exception();
    }
    {
      std::lock_guard lock(task->mutex);
      task->done = true;
    }
    task->completed.notify_one();
  }
}

void ExecuteOnReplayThread(const std::function<void()>& function) {
  if (!function) return;
  if (IsReplayThread()) {
    function();
    return;
  }

  auto task = std::make_shared<ReplayTask>();
  task->function = function;
  {
    std::lock_guard lock(g_queueMutex);
    g_queue.push_back(task);
    g_hasTasks.store(true, std::memory_order_release);
  }

  std::unique_lock lock(task->mutex);
  task->completed.wait(lock, [&] { return task->done; });
  if (task->error) std::rethrow_exception(task->error);
}

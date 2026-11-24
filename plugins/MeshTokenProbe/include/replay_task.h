#pragma once

#include "plugin.h"

#include <functional>

void ProcessReplayTasks();
void ExecuteOnReplayThread(const std::function<void()>& task);
bool IsReplayThread();

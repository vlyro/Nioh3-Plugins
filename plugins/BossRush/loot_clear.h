#pragma once

namespace bossrush_loot {

using LogFn = void (*)(const char*, ...);

void SetLogger(LogFn fn);
bool Init();
int ClearRemaining();

}  // namespace bossrush_loot

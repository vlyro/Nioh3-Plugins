#pragma once

#include "plugin.h"

bool InitializeDiagnostics(HMODULE pluginModule);
void RefreshDiagnosticModules();
void DiagnosticCheckpoint(const char* phase, uint32_t assetHash = 0, uintptr_t detail = 0);
void DiagnosticStage(const char* phase, uint32_t assetHash = 0, uintptr_t detail = 0);

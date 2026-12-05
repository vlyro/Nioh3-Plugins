#pragma once

#include <string>

// Exports the draw selected with F7/F8 as a self-contained package:
// selected.vb / selected.ib / selected.fmt, textures/*.dds and mod.ini.
void ExportSelectedDraw();

// Builds the loader's match string for the currently selected draw:
// count:stride:start:vbHash:ibHash:firstVertex:vertexCount
bool BuildSelectedDrawMatch(std::string& out);

#pragma once

#include <string>

// Exports the selection batch (F5: 1 / 10 / 25 draws) as mesh sets that sit side by side:
// 0.vb / 0.ib / 0.fmt / 0.ini / 0_textures/*.dds, 1.vb / … - the layout tool/blender_3dmigoto_nioh3.py
// imports in one pass, and one the loader picks up because every *.ini is a package.
void ExportSelectedDraw();

// Builds the loader's match string for the currently selected draw:
// count:stride:start:vbHash:ibHash:firstVertex:vertexCount
bool BuildSelectedDrawMatch(std::string& out);

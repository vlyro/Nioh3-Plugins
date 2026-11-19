// Walk and dump: find a mesh on screen without touching a debugger or a log.
//
// Hundreds of meshes are drawn every frame, so "the mesh I want" is not something the
// plugin can know by itself - the one signal only a human can give is visual. The flow is
// therefore: press the walk key, one candidate mesh stops being drawn, look at the screen,
// press again until the part you want disappears, then press the dump key. The dump writes
// the mesh plus an .ini whose Match= is already filled in, so no number is ever typed.
//
// The identity of a mesh is the triple the engine uses for it - index count, vertex stride
// and start index - plus the two buffer objects. That triple is stable across launches,
// which is exactly why the mod format keys on it.
#pragma once

#include "draw_table.h"
#include "plugin.h"

// Records what was drawn so the candidate list fills up while the game runs.
void MeshWalkObserve(const DrawSample& sample, uint32_t count, uint32_t start);

// True when this draw is the candidate currently being hidden. Runs on the replay thread.
bool MeshWalkShouldHide(const DrawSample& sample, uint32_t count, uint32_t start);

// Walk key: hide the next candidate (wrapping). Dump key: write the hidden candidate to
// Mesh_Mods/_dump and create a ready-to-edit .ini next to it.
void MeshWalkStep();
void MeshWalkDump();

void MeshWalkLog();

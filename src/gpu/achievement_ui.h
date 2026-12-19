#pragma once

#include "common/types.h"

struct ImDrawList;
struct ImFont;
struct ImVec2;

// Presenter thread only. A toast draws on the foreground list without an input window.
void achievement_trophy(ImDrawList* dl, ImVec2 center, float radius, u32 color);
void achievement_page(ImFont* heading);
bool achievement_toast_active();
void achievement_toast(ImFont* heading);

#pragma once

#include <windows.h>

// Makes a GStreamer/uxplay video sink window borderless while keeping it
// movable (drag anywhere on the video) and resizable (drag the edges or
// corners). Safe to call repeatedly on the same HWND.
void applyBorderlessVideoWindow(HWND hwnd);

// Enumerates the top-level windows of the given process and applies the
// borderless treatment to every GStreamer video sink window found.
void applyBorderlessToProcessVideoWindows(DWORD processId);

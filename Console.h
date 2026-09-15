// Console.h - line-oriented serial command interface.

#pragma once

#include <Arduino.h>

void consoleBegin();

// Call from loop(); reads without blocking and dispatches complete lines.
void consoleTick();

void consolePrintHelp(Print &out);
void consolePrintStatus(Print &out);

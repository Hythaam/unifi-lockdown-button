// Net.h - PoE Ethernet bring-up and link state.

#pragma once

#include <Arduino.h>

void netBegin();
void netTick();

// True once the interface has a link and an IP address.
bool netIsUp();

String netStatusLine();

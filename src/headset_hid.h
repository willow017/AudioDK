#pragma once

#include <stdbool.h>

void headset_hid_refresh(void);
int headset_hid_init(void);
void headset_recording_changed(bool active);

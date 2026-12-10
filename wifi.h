#ifndef DEBUG_BOX_WIFI_H
#define DEBUG_BOX_WIFI_H

#include <stdio.h>

int wifi_init(int demo);
void wifi_status(FILE *out);
const char *wifi_action(const char *action, char *body);

#endif

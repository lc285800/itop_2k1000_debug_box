#ifndef DEBUG_BOX_SERIAL_H
#define DEBUG_BOX_SERIAL_H

#include <stdio.h>

int serial_init(int demo);
void serial_status(FILE *out, unsigned long long since, unsigned limit);
const char *serial_action(const char *action, char *body);

#endif

#ifndef DEBUG_BOX_STATUS_H
#define DEBUG_BOX_STATUS_H

#include <stdio.h>

int box_status_init(int demo);
void box_status_read(FILE *out);
const char *box_status_test(const char *device);

#endif

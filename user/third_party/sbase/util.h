/* See LICENSE file for copyright and license details. */
#ifndef MINUX_SBASE_UTIL_H
#define MINUX_SBASE_UTIL_H

#include <stdio.h>

#include "arg.h"

void eprintf(const char *, ...);
void weprintf(const char *, ...);
int fshut(FILE *, const char *);

#endif

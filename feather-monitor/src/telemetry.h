#pragma once

#include <windows.h>
#include "monitor.h"

typedef struct FmTelemetry FmTelemetry;

/* target: "host:port" (port defaults to 8091 when omitted) */
FmTelemetry *fm_telemetry_create(const wchar_t *target);
void fm_telemetry_destroy(FmTelemetry *t);
BOOL fm_telemetry_send(FmTelemetry *t, const FmSnapshot *s);

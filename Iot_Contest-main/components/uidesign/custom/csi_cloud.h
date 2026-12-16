#pragma once

// Optional private backend. Leave unconfigured for on-device operation.
#if __has_include("csi_cloud_local.h")
#include "csi_cloud_local.h"
#define CSI_CLOUD_ENABLED 1
_Static_assert(sizeof(CSI_CLOUD_BASE_URL) > 1 &&
               sizeof(CSI_CLOUD_DEVICE_ID) > 1 &&
               sizeof(CSI_CLOUD_PROJECT_KEY) > 1, "Cloud configuration is incomplete");
#else
#define CSI_CLOUD_ENABLED 0
#define CSI_CLOUD_BASE_URL ""
#define CSI_CLOUD_DEVICE_ID ""
#define CSI_CLOUD_PROJECT_KEY ""
#endif

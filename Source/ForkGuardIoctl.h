#pragma once

#ifndef _KERNEL_MODE
#include <winioctl.h>
#endif

#define FG_DEVICE_TYPE 0x8337
#define FG_MAX_EVENTS 32

#define IOCTL_FG_SET_MAX_CHILDREN CTL_CODE(FG_DEVICE_TYPE, 0x800, METHOD_BUFFERED, FILE_WRITE_DATA)
#define IOCTL_FG_SET_ROOT_PID     CTL_CODE(FG_DEVICE_TYPE, 0x801, METHOD_BUFFERED, FILE_WRITE_DATA)
#define IOCTL_FG_CLEAR_ROOT       CTL_CODE(FG_DEVICE_TYPE, 0x802, METHOD_BUFFERED, FILE_WRITE_DATA)
#define IOCTL_FG_GET_EVENTS       CTL_CODE(FG_DEVICE_TYPE, 0x803, METHOD_BUFFERED, FILE_READ_DATA)
#define IOCTL_FG_SET_MAX_TREE_PROCESSES CTL_CODE(FG_DEVICE_TYPE, 0x804, METHOD_BUFFERED, FILE_WRITE_DATA)
#define IOCTL_FG_GET_RUN_STATS    CTL_CODE(FG_DEVICE_TYPE, 0x805, METHOD_BUFFERED, FILE_READ_DATA)

typedef struct _FG_MAX_CHILDREN_CONFIG {
    unsigned long MaxActiveChildren;
} FG_MAX_CHILDREN_CONFIG;

typedef struct _FG_ROOT_CONFIG {
    unsigned long ProcessId;
} FG_ROOT_CONFIG;

typedef struct _FG_TREE_LIMIT_CONFIG {
    unsigned long MaxTreeProcesses;
} FG_TREE_LIMIT_CONFIG;

typedef enum _FG_EVENT_KIND {
    FgEventChildLimit = 1,
    FgEventAllocationFailure = 2,
    FgEventTreeLimit = 3
} FG_EVENT_KIND;

typedef struct _FG_EVENT {
    unsigned long Kind;
    unsigned long ProcessId;
    unsigned long ParentProcessId;
    unsigned long ActiveChildren;
    long Status;
    unsigned long TreeProcessCount;
    unsigned long long Timestamp100ns;
} FG_EVENT;

typedef struct _FG_RUN_STATS {
    unsigned long CurrentProcessCount;
    unsigned long PeakProcessCount;
    unsigned long TotalProcessesCreated;
    unsigned long ChildLimitRejections;
    unsigned long TreeLimitRejections;
    unsigned long AllocationFailures;
} FG_RUN_STATS;

typedef struct _FG_EVENT_BUFFER {
    unsigned long Count;
    unsigned long Lost;
    FG_EVENT Events[FG_MAX_EVENTS];
} FG_EVENT_BUFFER;

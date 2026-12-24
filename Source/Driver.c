#include <ntifs.h>
#include <wdf.h>
#include "ForkGuardIoctl.h"

#define FG_POOL_TAG 'gFkF'

typedef struct _FG_PROCESS_RECORD {
    LIST_ENTRY Link;
    HANDLE ProcessId;
    HANDLE ParentProcessId;
    ULONG ActiveChildren;
    BOOLEAN IsRoot;
    BOOLEAN Exited;
} FG_PROCESS_RECORD, *PFG_PROCESS_RECORD;

static WDFDRIVER g_Driver;
static WDFDEVICE g_Device;
static WDFTIMER g_StateTimer;
static FAST_MUTEX g_StateLock;
static LIST_ENTRY g_ProcessRecords;
static ULONG g_MaxActiveChildren = 2;
static ULONG g_MaxTreeProcesses = 32;
static FG_RUN_STATS g_RunStats;
static HANDLE g_RootProcessId;
static FG_EVENT g_Events[FG_MAX_EVENTS];
static ULONG g_EventHead;
static ULONG g_EventCount;
static ULONG g_LostEvents;
static BOOLEAN g_NotifyRegistered;

static VOID
FgEvtStateTimer(_In_ WDFTIMER Timer)
{
    HANDLE rootProcessId;
    FG_RUN_STATS stats;
    ULONG maxActiveChildren;
    ULONG maxTreeProcesses;

    ExAcquireFastMutex(&g_StateLock);
    rootProcessId = g_RootProcessId;
    stats = g_RunStats;
    maxActiveChildren = g_MaxActiveChildren;
    maxTreeProcesses = g_MaxTreeProcesses;
    ExReleaseFastMutex(&g_StateLock);

    if (rootProcessId == NULL) {
        return;
    }

    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL,
        "ForkGuard: root=%p active=%lu peak=%lu created=%lu maxTree=%lu maxChildren=%lu blockedTree=%lu blockedChildren=%lu allocFailures=%lu\n",
        rootProcessId,
        stats.CurrentProcessCount,
        stats.PeakProcessCount,
        stats.TotalProcessesCreated,
        maxTreeProcesses,
        maxActiveChildren,
        stats.TreeLimitRejections,
        stats.ChildLimitRejections,
        stats.AllocationFailures);

    // Passive-level KMDF timers are one-shot; rearm after each report.
    WdfTimerStart(Timer, WDF_REL_TIMEOUT_IN_MS(100));
}

static PFG_PROCESS_RECORD
FgFindProcessLocked(_In_ HANDLE ProcessId)
{
    PLIST_ENTRY link;
    for (link = g_ProcessRecords.Flink; link != &g_ProcessRecords; link = link->Flink) {
        PFG_PROCESS_RECORD record = CONTAINING_RECORD(link, FG_PROCESS_RECORD, Link);
        if (record->ProcessId == ProcessId) {
            return record;
        }
    }
    return NULL;
}

static VOID
FgPushEventLocked(
    _In_ FG_EVENT_KIND Kind,
    _In_ HANDLE ProcessId,
    _In_ HANDLE ParentProcessId,
    _In_ ULONG ActiveChildren,
    _In_ NTSTATUS Status)
{
    ULONG index;
    FG_EVENT event = { 0 };

    event.Kind = (ULONG)Kind;
    event.ProcessId = HandleToULong(ProcessId);
    event.ParentProcessId = HandleToULong(ParentProcessId);
    event.ActiveChildren = ActiveChildren;
    event.Status = Status;
    event.TreeProcessCount = g_RunStats.CurrentProcessCount;
    event.Timestamp100ns = KeQueryInterruptTime();

    if (Kind == FgEventChildLimit) {
        ++g_RunStats.ChildLimitRejections;
    } else if (Kind == FgEventTreeLimit) {
        ++g_RunStats.TreeLimitRejections;
    } else if (Kind == FgEventAllocationFailure) {
        ++g_RunStats.AllocationFailures;
    }

    if (g_EventCount == FG_MAX_EVENTS) {
        g_EventHead = (g_EventHead + 1) % FG_MAX_EVENTS;
        --g_EventCount;
        ++g_LostEvents;
    }
    index = (g_EventHead + g_EventCount) % FG_MAX_EVENTS;
    g_Events[index] = event;
    ++g_EventCount;
}

static VOID
FgFreeAllProcessesLocked(VOID)
{
    while (!IsListEmpty(&g_ProcessRecords)) {
        PLIST_ENTRY link = RemoveHeadList(&g_ProcessRecords);
        PFG_PROCESS_RECORD record = CONTAINING_RECORD(link, FG_PROCESS_RECORD, Link);
        ExFreePoolWithTag(record, FG_POOL_TAG);
    }
    g_RootProcessId = NULL;
    RtlZeroMemory(&g_RunStats, sizeof(g_RunStats));
    g_EventHead = 0;
    g_EventCount = 0;
    g_LostEvents = 0;
}

static VOID
FgOnProcessExitLocked(_In_ HANDLE ProcessId)
{
    PFG_PROCESS_RECORD record = FgFindProcessLocked(ProcessId);

    if (record == NULL) {
        return;
    }

    if (record->Exited) {
        return;
    }

    record->Exited = TRUE;
    if (g_RunStats.CurrentProcessCount != 0) {
        --g_RunStats.CurrentProcessCount;
    }
    {
        PFG_PROCESS_RECORD parent = FgFindProcessLocked(record->ParentProcessId);
        if (parent != NULL && parent->ActiveChildren != 0) {
            --parent->ActiveChildren;
        }
    }

    if (record->ActiveChildren != 0) {
        return;
    }

    while (record != NULL) {
        PFG_PROCESS_RECORD parent = FgFindProcessLocked(record->ParentProcessId);

        RemoveEntryList(&record->Link);
        ExFreePoolWithTag(record, FG_POOL_TAG);

        if (parent == NULL) {
            break;
        }
        if (!parent->Exited || parent->ActiveChildren != 0) {
            break;
        }
        record = parent;
    }
}

static VOID
FgProcessNotifyEx(
    _Inout_ PEPROCESS Process,
    _In_ HANDLE ProcessId,
    _Inout_opt_ PPS_CREATE_NOTIFY_INFO CreateInfo)
{
    UNREFERENCED_PARAMETER(Process);

    ExAcquireFastMutex(&g_StateLock);
    if (CreateInfo == NULL) {
        FgOnProcessExitLocked(ProcessId);
        ExReleaseFastMutex(&g_StateLock);
        return;
    }

    {
        PFG_PROCESS_RECORD parent = FgFindProcessLocked(CreateInfo->ParentProcessId);
        PFG_PROCESS_RECORD child;

        if (parent == NULL) {
            ExReleaseFastMutex(&g_StateLock);
            return;
        }

        if (parent->ActiveChildren >= g_MaxActiveChildren) {
            CreateInfo->CreationStatus = STATUS_QUOTA_EXCEEDED;
            FgPushEventLocked(FgEventChildLimit, ProcessId, CreateInfo->ParentProcessId,
                parent->ActiveChildren, STATUS_QUOTA_EXCEEDED);
            ExReleaseFastMutex(&g_StateLock);
            return;
        }

        if (g_RunStats.CurrentProcessCount >= g_MaxTreeProcesses) {
            CreateInfo->CreationStatus = STATUS_QUOTA_EXCEEDED;
            FgPushEventLocked(FgEventTreeLimit, ProcessId, CreateInfo->ParentProcessId,
                parent->ActiveChildren, STATUS_QUOTA_EXCEEDED);
            ExReleaseFastMutex(&g_StateLock);
            return;
        }

        child = (PFG_PROCESS_RECORD)ExAllocatePool2(POOL_FLAG_NON_PAGED,
            sizeof(FG_PROCESS_RECORD), FG_POOL_TAG);
        if (child == NULL) {
            CreateInfo->CreationStatus = STATUS_INSUFFICIENT_RESOURCES;
            FgPushEventLocked(FgEventAllocationFailure, ProcessId, CreateInfo->ParentProcessId,
                parent->ActiveChildren, STATUS_INSUFFICIENT_RESOURCES);
            ExReleaseFastMutex(&g_StateLock);
            return;
        }

        RtlZeroMemory(child, sizeof(*child));
        child->ProcessId = ProcessId;
        child->ParentProcessId = CreateInfo->ParentProcessId;
        InsertTailList(&g_ProcessRecords, &child->Link);
        ++parent->ActiveChildren;
        ++g_RunStats.CurrentProcessCount;
        ++g_RunStats.TotalProcessesCreated;
        if (g_RunStats.PeakProcessCount < g_RunStats.CurrentProcessCount) {
            g_RunStats.PeakProcessCount = g_RunStats.CurrentProcessCount;
        }
    }
    ExReleaseFastMutex(&g_StateLock);
}

static VOID
FgEvtIoDeviceControl(
    _In_ WDFQUEUE Queue,
    _In_ WDFREQUEST Request,
    _In_ size_t OutputBufferLength,
    _In_ size_t InputBufferLength,
    _In_ ULONG IoControlCode)
{
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    size_t information = 0;
    PVOID input = NULL;
    PVOID output = NULL;
    UNREFERENCED_PARAMETER(Queue);
    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);

    switch (IoControlCode) {
    case IOCTL_FG_SET_MAX_CHILDREN:
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(FG_MAX_CHILDREN_CONFIG), &input, NULL);
        if (NT_SUCCESS(status)) {
            FG_MAX_CHILDREN_CONFIG config = *(FG_MAX_CHILDREN_CONFIG*)input;
            if (config.MaxActiveChildren == 0 || config.MaxActiveChildren > 4096) {
                status = STATUS_INVALID_PARAMETER;
            } else {
                ExAcquireFastMutex(&g_StateLock);
                g_MaxActiveChildren = config.MaxActiveChildren;
                ExReleaseFastMutex(&g_StateLock);
            }
        }
        break;

    case IOCTL_FG_SET_MAX_TREE_PROCESSES:
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(FG_TREE_LIMIT_CONFIG), &input, NULL);
        if (NT_SUCCESS(status)) {
            FG_TREE_LIMIT_CONFIG config = *(FG_TREE_LIMIT_CONFIG*)input;
            if (config.MaxTreeProcesses == 0 || config.MaxTreeProcesses > 65536) {
                status = STATUS_INVALID_PARAMETER;
            } else {
                ExAcquireFastMutex(&g_StateLock);
                g_MaxTreeProcesses = config.MaxTreeProcesses;
                ExReleaseFastMutex(&g_StateLock);
            }
        }
        break;

    case IOCTL_FG_SET_ROOT_PID:
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(FG_ROOT_CONFIG), &input, NULL);
        if (NT_SUCCESS(status)) {
            FG_ROOT_CONFIG config = *(FG_ROOT_CONFIG*)input;
            PEPROCESS process = NULL;
            PFG_PROCESS_RECORD root;
            if (config.ProcessId == 0) {
                status = STATUS_INVALID_PARAMETER;
                break;
            }
            status = PsLookupProcessByProcessId(ULongToHandle(config.ProcessId), &process);
            if (!NT_SUCCESS(status)) {
                break;
            }
            ObDereferenceObject(process);
            root = (PFG_PROCESS_RECORD)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                sizeof(FG_PROCESS_RECORD), FG_POOL_TAG);
            if (root == NULL) {
                status = STATUS_INSUFFICIENT_RESOURCES;
                break;
            }
            RtlZeroMemory(root, sizeof(*root));
            root->ProcessId = ULongToHandle(config.ProcessId);
            root->IsRoot = TRUE;
            if (g_StateTimer != NULL) {
                WdfTimerStop(g_StateTimer, TRUE);
            }
            ExAcquireFastMutex(&g_StateLock);
            FgFreeAllProcessesLocked();
            InsertTailList(&g_ProcessRecords, &root->Link);
            g_RootProcessId = root->ProcessId;
            g_RunStats.CurrentProcessCount = 1;
            g_RunStats.PeakProcessCount = 1;
            g_RunStats.TotalProcessesCreated = 1;
            ExReleaseFastMutex(&g_StateLock);
            WdfTimerStart(g_StateTimer, WDF_REL_TIMEOUT_IN_MS(100));
        }
        break;

    case IOCTL_FG_CLEAR_ROOT:
        if (g_StateTimer != NULL) {
            WdfTimerStop(g_StateTimer, TRUE);
        }
        ExAcquireFastMutex(&g_StateLock);
        FgFreeAllProcessesLocked();
        ExReleaseFastMutex(&g_StateLock);
        status = STATUS_SUCCESS;
        break;

    case IOCTL_FG_GET_EVENTS:
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(FG_EVENT_BUFFER), &output, NULL);
        if (NT_SUCCESS(status)) {
            FG_EVENT_BUFFER* buffer = (FG_EVENT_BUFFER*)output;
            ULONG i;
            RtlZeroMemory(buffer, sizeof(*buffer));
            ExAcquireFastMutex(&g_StateLock);
            buffer->Count = g_EventCount;
            buffer->Lost = g_LostEvents;
            for (i = 0; i < g_EventCount; ++i) {
                buffer->Events[i] = g_Events[(g_EventHead + i) % FG_MAX_EVENTS];
            }
            g_EventHead = 0;
            g_EventCount = 0;
            g_LostEvents = 0;
            ExReleaseFastMutex(&g_StateLock);

            for (i = 0; i < buffer->Count; ++i) {
                const FG_EVENT* event = &buffer->Events[i];
                const char* eventName = "unknown";
                switch ((FG_EVENT_KIND)event->Kind) {
                case FgEventChildLimit:
                    eventName = "child-limit";
                    break;
                case FgEventTreeLimit:
                    eventName = "tree-limit";
                    break;
                case FgEventAllocationFailure:
                    eventName = "allocation-failure";
                    break;
                }

                DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL,
                    "ForkGuard: delivering %s event to user-mode controller: pid=%lu parent=%lu activeChildren=%lu tree=%lu status=0x%08lX; controller will terminate the monitored tree\n",
                    eventName,
                    event->ProcessId,
                    event->ParentProcessId,
                    event->ActiveChildren,
                    event->TreeProcessCount,
                    (ULONG)event->Status);
            }
            information = sizeof(*buffer);
        }
        break;

    case IOCTL_FG_GET_RUN_STATS:
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(FG_RUN_STATS), &output, NULL);
        if (NT_SUCCESS(status)) {
            ExAcquireFastMutex(&g_StateLock);
            *(FG_RUN_STATS*)output = g_RunStats;
            ExReleaseFastMutex(&g_StateLock);
            information = sizeof(FG_RUN_STATS);
        }
        break;

    default:
        break;
    }

    WdfRequestCompleteWithInformation(Request, status, information);
}

static VOID
FgEvtDriverUnload(_In_ WDFDRIVER Driver)
{
    UNREFERENCED_PARAMETER(Driver);
    if (g_StateTimer != NULL) {
        WdfTimerStop(g_StateTimer, TRUE);
    }
    if (g_NotifyRegistered) {
        PsSetCreateProcessNotifyRoutineEx(FgProcessNotifyEx, TRUE);
        g_NotifyRegistered = FALSE;
    }
    ExAcquireFastMutex(&g_StateLock);
    FgFreeAllProcessesLocked();
    ExReleaseFastMutex(&g_StateLock);
}

NTSTATUS
DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
    NTSTATUS status;
    WDF_DRIVER_CONFIG driverConfig;
    WDF_OBJECT_ATTRIBUTES attributes;
    PWDFDEVICE_INIT deviceInit;
    WDF_IO_QUEUE_CONFIG queueConfig;
    WDF_OBJECT_ATTRIBUTES queueAttributes;
    WDF_OBJECT_ATTRIBUTES timerAttributes;
    WDFQUEUE queue;
    WDF_TIMER_CONFIG timerConfig;
    DECLARE_CONST_UNICODE_STRING(sddl, L"D:P(A;;GA;;;SY)(A;;GA;;;BA)");
    DECLARE_CONST_UNICODE_STRING(deviceName, L"\\Device\\ForkGuard");
    DECLARE_CONST_UNICODE_STRING(symbolicLink, L"\\DosDevices\\ForkGuard");

    ExInitializeFastMutex(&g_StateLock);
    InitializeListHead(&g_ProcessRecords);

    WDF_DRIVER_CONFIG_INIT(&driverConfig, WDF_NO_EVENT_CALLBACK);
    driverConfig.EvtDriverUnload = FgEvtDriverUnload;
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    status = WdfDriverCreate(DriverObject, RegistryPath, &attributes, &driverConfig, &g_Driver);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    deviceInit = WdfControlDeviceInitAllocate(g_Driver, &sddl);
    if (deviceInit == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    WdfDeviceInitSetDeviceType(deviceInit, FILE_DEVICE_UNKNOWN);
    WdfDeviceInitSetCharacteristics(deviceInit, FILE_DEVICE_SECURE_OPEN, FALSE);
    status = WdfDeviceInitAssignName(deviceInit, &deviceName);
    if (!NT_SUCCESS(status)) {
        WdfDeviceInitFree(deviceInit);
        return status;
    }
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    status = WdfDeviceCreate(&deviceInit, &attributes, &g_Device);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    status = WdfDeviceCreateSymbolicLink(g_Device, &symbolicLink);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queueConfig, WdfIoQueueDispatchSequential);
    queueConfig.EvtIoDeviceControl = FgEvtIoDeviceControl;
    WDF_OBJECT_ATTRIBUTES_INIT(&queueAttributes);
    queueAttributes.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfIoQueueCreate(g_Device, &queueConfig, &queueAttributes, &queue);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_TIMER_CONFIG_INIT(&timerConfig, FgEvtStateTimer);
    timerConfig.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&timerAttributes);
    timerAttributes.ParentObject = g_Device;
    timerAttributes.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfTimerCreate(&timerConfig, &timerAttributes, &g_StateTimer);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = PsSetCreateProcessNotifyRoutineEx(FgProcessNotifyEx, FALSE);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    g_NotifyRegistered = TRUE;
    WdfControlFinishInitializing(g_Device);
    return STATUS_SUCCESS;
}

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <TlHelp32.h>
#include <Psapi.h>
#include <conio.h>
#include <algorithm>
#include <chrono>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "ForkGuardIoctl.h"

namespace {

struct Settings {
    int cpuPercent = 90;
    int cpuWindowSeconds = 2;
    DWORD maxActiveChildren = 2;
    DWORD maxTreeProcesses = 32;
    DWORD memoryLimitMiB = 128;
    DWORD vmMemoryLimitPercent = 75;
    std::wstring targetCommand;
};

struct ProcessInfo {
    DWORD pid;
    DWORD parentPid;
};

struct CpuSample {
    double percent = 0.0;
    DWORD processCount = 0;
};

struct RunSummary {
    ULONGLONG durationMs = 0;
    DWORD totalProcessesCreated = 0;
    DWORD peakProcessCount = 0;
    DWORD childLimitRejections = 0;
    DWORD treeLimitRejections = 0;
    DWORD allocationFailures = 0;
    ULONGLONG peakTreePrivateBytes = 0;
    ULONGLONG peakRootPrivateBytes = 0;
    ULONGLONG peakSingleProcessPrivateBytes = 0;
    DWORD peakSingleProcessPid = 0;
    double peakCpuPercent = 0.0;
    DWORD peakVmMemoryPercent = 0;
    DWORD processesStillActive = 0;
};

struct MemorySample {
    DWORD processCount = 0;
    ULONGLONG treePrivateBytes = 0;
    ULONGLONG rootPrivateBytes = 0;
    ULONGLONG largestProcessPrivateBytes = 0;
    DWORD largestProcessPid = 0;
};

std::wstring DefaultForkBombCommand()
{
    wchar_t modulePath[MAX_PATH] = {};
    const DWORD length = GetModuleFileNameW(nullptr, modulePath, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) {
        return L"cmd.exe /d /c fork_bomb.cmd";
    }

    const std::wstring scriptPath =
        (std::filesystem::path(modulePath).parent_path() / L"fork_bomb.cmd").wstring();
    return L"cmd.exe /d /c \"\"" + scriptPath + L"\"\"";
}

std::wstring ConfigPath()
{
    wchar_t localAppData[MAX_PATH] = {};
    DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, MAX_PATH);
    std::filesystem::path dir = length && length < MAX_PATH
        ? std::filesystem::path(localAppData) / L"ForkGuard"
        : std::filesystem::temp_directory_path() / L"ForkGuard";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return (dir / L"forkguard.ini").wstring();
}

void LoadSettings(Settings& settings)
{
    std::wifstream file(ConfigPath());
    std::wstring line;
    while (std::getline(file, line)) {
        const auto equals = line.find(L'=');
        if (equals == std::wstring::npos) continue;
        const auto key = line.substr(0, equals);
        const auto value = line.substr(equals + 1);
        try {
            if (key == L"cpu_percent") settings.cpuPercent = std::clamp(std::stoi(value), 1, 100);
            else if (key == L"cpu_window_seconds") settings.cpuWindowSeconds = std::clamp(std::stoi(value), 1, 60);
            else if (key == L"max_active_children") settings.maxActiveChildren = std::clamp(std::stoul(value), 1ul, 4096ul);
            else if (key == L"max_tree_processes") settings.maxTreeProcesses = std::clamp(std::stoul(value), 1ul, 65536ul);
            else if (key == L"memory_limit_mib") settings.memoryLimitMiB = std::clamp(std::stoul(value), 64ul, 65536ul);
            else if (key == L"vm_memory_limit_percent") settings.vmMemoryLimitPercent = std::clamp(std::stoul(value), 50ul, 95ul);
            else if (key == L"target_command") settings.targetCommand = value;
        } catch (...) {
            // Keep the safe built-in default when one setting is malformed.
        }
    }
}

bool SaveSettings(const Settings& settings)
{
    std::wofstream file(ConfigPath(), std::ios::trunc);
    if (!file) return false;
    file << L"cpu_percent=" << settings.cpuPercent << L'\n'
         << L"cpu_window_seconds=" << settings.cpuWindowSeconds << L'\n'
         << L"max_active_children=" << settings.maxActiveChildren << L'\n'
         << L"max_tree_processes=" << settings.maxTreeProcesses << L'\n'
         << L"memory_limit_mib=" << settings.memoryLimitMiB << L'\n'
         << L"vm_memory_limit_percent=" << settings.vmMemoryLimitPercent << L'\n'
         << L"target_command=" << settings.targetCommand << L'\n';
    return static_cast<bool>(file);
}

std::vector<ProcessInfo> GetProcesses()
{
    std::vector<ProcessInfo> result;
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return result;

    PROCESSENTRY32W entry = {};
    entry.dwSize = sizeof(entry);
    if (Process32FirstW(snapshot, &entry)) {
        do {
            result.push_back({ entry.th32ProcessID, entry.th32ParentProcessID });
        } while (Process32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return result;
}

bool IsDescendantOf(DWORD pid, DWORD root, const std::unordered_map<DWORD, DWORD>& parents)
{
    std::unordered_set<DWORD> seen;
    DWORD current = pid;
    for (unsigned depth = 0; depth < 256; ++depth) {
        if (current == root) return pid != root;
        if (!seen.insert(current).second) return false;
        const auto it = parents.find(current);
        if (it == parents.end() || it->second == 0 || it->second == current) return false;
        current = it->second;
    }
    return false;
}

std::vector<ProcessInfo> GetTree(DWORD root)
{
    auto processes = GetProcesses();
    std::unordered_map<DWORD, DWORD> parents;
    for (const auto& process : processes) parents[process.pid] = process.parentPid;
    std::vector<ProcessInfo> tree;
    for (const auto& process : processes) {
        if (process.pid == root || IsDescendantOf(process.pid, root, parents)) tree.push_back(process);
    }
    return tree;
}

unsigned DepthFromRoot(DWORD pid, DWORD root, const std::unordered_map<DWORD, DWORD>& parents)
{
    unsigned depth = 0;
    DWORD current = pid;
    while (current != root && depth < 256) {
        const auto it = parents.find(current);
        if (it == parents.end() || it->second == current) return 0;
        current = it->second;
        ++depth;
    }
    return current == root ? depth : 0;
}

void TerminateTree(DWORD root)
{
    for (int pass = 0; pass < 4; ++pass) {
        const auto tree = GetTree(root);
        std::unordered_map<DWORD, DWORD> parents;
        for (const auto& process : tree) parents[process.pid] = process.parentPid;
        auto ordered = tree;
        std::sort(ordered.begin(), ordered.end(), [&](const ProcessInfo& a, const ProcessInfo& b) {
            return DepthFromRoot(a.pid, root, parents) > DepthFromRoot(b.pid, root, parents);
        });
        for (const auto& process : ordered) {
            HANDLE handle = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, process.pid);
            if (!handle) continue;
            TerminateProcess(handle, ERROR_PROCESS_ABORTED);
            WaitForSingleObject(handle, 1000);
            CloseHandle(handle);
        }
    }
}

bool GetProcessCpu100ns(DWORD pid, ULONGLONG& cpu100ns)
{
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) return false;
    FILETIME creation = {}, exit = {}, kernel = {}, user = {};
    const BOOL ok = GetProcessTimes(process, &creation, &exit, &kernel, &user);
    CloseHandle(process);
    if (!ok) return false;
    ULARGE_INTEGER k = {}, u = {};
    k.LowPart = kernel.dwLowDateTime; k.HighPart = kernel.dwHighDateTime;
    u.LowPart = user.dwLowDateTime; u.HighPart = user.dwHighDateTime;
    cpu100ns = k.QuadPart + u.QuadPart;
    return true;
}

CpuSample SampleTreeCpu(DWORD root, std::unordered_map<DWORD, ULONGLONG>& previous,
                        ULONGLONG elapsedMs)
{
    CpuSample sample;
    const auto tree = GetTree(root);
    sample.processCount = static_cast<DWORD>(tree.size());
    ULONGLONG delta100ns = 0;
    for (const auto& process : tree) {
        ULONGLONG current = 0;
        if (!GetProcessCpu100ns(process.pid, current)) continue;
        const auto old = previous.find(process.pid);
        if (old != previous.end() && current >= old->second) delta100ns += current - old->second;
        previous[process.pid] = current;
    }
    const DWORD processors = std::max<DWORD>(1, GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
    if (elapsedMs != 0) {
        const double cpuSeconds = static_cast<double>(delta100ns) / 10000000.0;
        const double wallSeconds = static_cast<double>(elapsedMs) / 1000.0;
        sample.percent = std::clamp(cpuSeconds / (wallSeconds * processors) * 100.0, 0.0, 100.0);
    }
    return sample;
}

MemorySample SampleTreePrivateMemory(DWORD root)
{
    const auto tree = GetTree(root);
    MemorySample sample;
    sample.processCount = static_cast<DWORD>(tree.size());
    for (const auto& processInfo : tree) {
        HANDLE process = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, processInfo.pid);
        if (!process) continue;

        PROCESS_MEMORY_COUNTERS_EX counters = {};
        counters.cb = sizeof(counters);
        const BOOL ok = GetProcessMemoryInfo(process,
            reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters), sizeof(counters));
        CloseHandle(process);
        if (ok) {
            const ULONGLONG privateBytes = static_cast<ULONGLONG>(counters.PrivateUsage);
            sample.treePrivateBytes += privateBytes;
            if (processInfo.pid == root) sample.rootPrivateBytes = privateBytes;
            if (privateBytes > sample.largestProcessPrivateBytes) {
                sample.largestProcessPrivateBytes = privateBytes;
                sample.largestProcessPid = processInfo.pid;
            }
        }
    }
    return sample;
}

HANDLE OpenDriver()
{
    return CreateFileW(L"\\\\.\\ForkGuard", GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
}

bool SetDriverMaxChildren(HANDLE driver, DWORD limit)
{
    FG_MAX_CHILDREN_CONFIG config = { limit };
    DWORD returned = 0;
    return DeviceIoControl(driver, static_cast<DWORD>(IOCTL_FG_SET_MAX_CHILDREN), &config, static_cast<DWORD>(sizeof(config)),
        nullptr, 0, &returned, nullptr) != FALSE;
}

bool SetDriverMaxTreeProcesses(HANDLE driver, DWORD limit)
{
    FG_TREE_LIMIT_CONFIG config = { limit };
    DWORD returned = 0;
    return DeviceIoControl(driver, static_cast<DWORD>(IOCTL_FG_SET_MAX_TREE_PROCESSES),
        &config, static_cast<DWORD>(sizeof(config)), nullptr, 0, &returned, nullptr) != FALSE;
}

bool SetDriverRoot(HANDLE driver, DWORD pid)
{
    FG_ROOT_CONFIG config = { pid };
    DWORD returned = 0;
    return DeviceIoControl(driver, static_cast<DWORD>(IOCTL_FG_SET_ROOT_PID), &config, static_cast<DWORD>(sizeof(config)),
        nullptr, 0, &returned, nullptr) != FALSE;
}

void ClearDriverRoot(HANDLE driver)
{
    DWORD returned = 0;
    DeviceIoControl(driver, static_cast<DWORD>(IOCTL_FG_CLEAR_ROOT), nullptr, 0, nullptr, 0, &returned, nullptr);
}

bool ReadDriverEvents(HANDLE driver, FG_EVENT_BUFFER& events)
{
    DWORD returned = 0;
    ZeroMemory(&events, sizeof(events));
    return DeviceIoControl(driver, static_cast<DWORD>(IOCTL_FG_GET_EVENTS), nullptr, 0, &events,
        static_cast<DWORD>(sizeof(events)), &returned, nullptr) != FALSE;
}

bool ReadDriverRunStats(HANDLE driver, FG_RUN_STATS& stats)
{
    DWORD returned = 0;
    ZeroMemory(&stats, sizeof(stats));
    return DeviceIoControl(driver, static_cast<DWORD>(IOCTL_FG_GET_RUN_STATS), nullptr, 0,
        &stats, static_cast<DWORD>(sizeof(stats)), &returned, nullptr) != FALSE;
}

bool LaunchSuspended(const std::wstring& command, PROCESS_INFORMATION& process)
{
    STARTUPINFOW startup = {};
    startup.cb = sizeof(startup);
    std::vector<wchar_t> mutableCommand(command.begin(), command.end());
    mutableCommand.push_back(L'\0');
    return CreateProcessW(nullptr, mutableCommand.data(), nullptr, nullptr, FALSE,
        CREATE_SUSPENDED, nullptr, nullptr, &startup, &process) != FALSE;
}

bool GetPhysicalMemory(DWORD& usedPercent, ULONGLONG& totalBytes, ULONGLONG& usedBytes)
{
    MEMORYSTATUSEX memory = {};
    memory.dwLength = sizeof(memory);
    if (!GlobalMemoryStatusEx(&memory) || memory.ullTotalPhys == 0) return false;
    usedPercent = memory.dwMemoryLoad;
    totalBytes = memory.ullTotalPhys;
    usedBytes = memory.ullTotalPhys - memory.ullAvailPhys;
    return true;
}

HANDLE CreateGuardedJob(DWORD requestedLimitMiB, DWORD vmLimitPercent, ULONGLONG& jobLimitBytes,
                        std::wstring& error)
{
    DWORD currentPercent = 0;
    ULONGLONG totalBytes = 0, usedBytes = 0;
    if (!GetPhysicalMemory(currentPercent, totalBytes, usedBytes)) {
        error = L"Could not read guest physical memory; refusing to launch without the VM RAM guard.";
        return nullptr;
    }
    const DWORD stopPercent = vmLimitPercent > 5 ? vmLimitPercent - 5 : 1;
    if (currentPercent >= stopPercent) {
        error = L"VM RAM is already at the guard level (" + std::to_wstring(currentPercent)
            + L"%); free memory before launching a workload.";
        return nullptr;
    }
    const ULONGLONG stopBytes = totalBytes * stopPercent / 100;
    const ULONGLONG headroomBytes = stopBytes > usedBytes ? stopBytes - usedBytes : 0;
    const ULONGLONG configuredTreeBytes = static_cast<ULONGLONG>(requestedLimitMiB) * 1024ull * 1024ull;
    jobLimitBytes = configuredTreeBytes < headroomBytes ? configuredTreeBytes : headroomBytes;
    if (jobLimitBytes < 64ull * 1024ull * 1024ull) {
        error = L"Less than 64 MiB of guarded RAM headroom remains; refusing to launch.";
        return nullptr;
    }

    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (!job) {
        error = L"Could not create the Windows Job Object memory guard (error "
            + std::to_wstring(GetLastError()) + L").";
        return nullptr;
    }
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_JOB_MEMORY | JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    limits.JobMemoryLimit = static_cast<SIZE_T>(jobLimitBytes);
    if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits))) {
        const DWORD code = GetLastError();
        CloseHandle(job);
        error = L"Could not configure the Job Object memory guard (error " + std::to_wstring(code) + L").";
        return nullptr;
    }
    return job;
}

void ClearScreen()
{
    HANDLE output = GetStdHandle(STD_OUTPUT_HANDLE);
    CONSOLE_SCREEN_BUFFER_INFO info = {};
    if (!GetConsoleScreenBufferInfo(output, &info)) return;
    DWORD written = 0;
    const DWORD cells = static_cast<DWORD>(info.dwSize.X) * static_cast<DWORD>(info.dwSize.Y);
    COORD origin = { 0, 0 };
    FillConsoleOutputCharacterW(output, L' ', cells, origin, &written);
    FillConsoleOutputAttribute(output, info.wAttributes, cells, origin, &written);
    SetConsoleCursorPosition(output, origin);
}

void EditCommand(Settings& settings)
{
    ClearScreen();
    std::wcout << L"Enter the command to monitor (for example: cmd.exe /c ...):\n> ";
    std::wstring command;
    std::getline(std::wcin, command);
    if (!command.empty()) settings.targetCommand = command;
}

void Render(const Settings& settings, int selected, DWORD rootPid, double cpu, ULONGLONG memoryMiB,
            DWORD processCount, const std::wstring& status, bool driverReady)
{
    ClearScreen();
    const std::wstring marker = L"  ";
    const auto row = [&](int index, const std::wstring& label, const std::wstring& value) {
        std::wcout << (selected == index ? L"> " : marker) << label << L": " << value << L"\n";
    };
    std::wcout << L"ForkGuard - process tree monitor\n"
               << L"Arrow keys: select/change | Enter: edit/run | F5: save | Esc: exit\n\n";
    row(0, L"Tree CPU limit (%)", std::to_wstring(settings.cpuPercent));
    row(1, L"CPU limit window (s)", std::to_wstring(settings.cpuWindowSeconds));
    row(2, L"Max active direct children per process", std::to_wstring(settings.maxActiveChildren));
    row(3, L"Max processes in tree (including root)", std::to_wstring(settings.maxTreeProcesses));
    row(4, L"Tree memory limit (MiB)", std::to_wstring(settings.memoryLimitMiB));
    row(5, L"Maximum VM physical RAM (%)", std::to_wstring(settings.vmMemoryLimitPercent) + L" (stop at "
        + std::to_wstring(settings.vmMemoryLimitPercent - 5) + L"% for safety)");
    row(6, L"Command", settings.targetCommand.empty() ? L"<not set>" : settings.targetCommand);
    row(7, L"Launch and monitor", rootPid ? L"monitoring PID " + std::to_wstring(rootPid) : L"Press Enter");
    row(8, L"Save settings", L"Press Enter");
    row(9, L"Exit", L"Press Esc");
    DWORD vmMemoryPercent = 0; ULONGLONG totalBytes = 0, usedBytes = 0;
    const bool memoryAvailable = GetPhysicalMemory(vmMemoryPercent, totalBytes, usedBytes);
    std::wcout << L"\nDriver: " << (driverReady ? L"available" : L"not connected")
               << L" | Tree: " << processCount << L" processes | CPU: "
               << static_cast<int>(cpu) << L"% | Private memory: " << memoryMiB << L" MiB\n"
               << L"VM physical RAM: " << (memoryAvailable ? std::to_wstring(vmMemoryPercent) + L"%" : L"unavailable") << L"\n"
               << status << L"\n";
}

void ShowRunSummary(const RunSummary& summary, const std::wstring& stopReason, bool driverStatsAvailable,
                    bool waitForKey = true)
{
    ClearScreen();
    std::wcout << L"ForkGuard - run summary\n\n"
               << L"Stop reason: " << stopReason << L"\n"
               << L"Elapsed time: " << (summary.durationMs / 1000.0) << L" s\n";
    if (driverStatsAvailable) {
        std::wcout << L"Processes created (root included): " << summary.totalProcessesCreated << L"\n"
                   << L"Peak simultaneous processes: " << summary.peakProcessCount << L"\n"
                   << L"Processes still active at collection: " << summary.processesStillActive << L"\n"
                   << L"Starts rejected by direct-child limit: " << summary.childLimitRejections << L"\n"
                   << L"Starts rejected by tree-wide limit: " << summary.treeLimitRejections << L"\n"
                   << L"Driver tracking allocation failures: " << summary.allocationFailures << L"\n";
    } else {
        std::wcout << L"Driver run statistics: unavailable\n";
    }
    std::wcout << L"Peak sampled tree private commit: "
               << (summary.peakTreePrivateBytes / (1024ull * 1024ull)) << L" MiB\n"
               << L"Peak sampled root private commit: "
               << (summary.peakRootPrivateBytes / (1024ull * 1024ull)) << L" MiB\n"
               << L"Peak sampled single-process private commit: "
               << (summary.peakSingleProcessPrivateBytes / (1024ull * 1024ull)) << L" MiB (PID "
               << summary.peakSingleProcessPid << L")\n"
               << L"Peak normalized tree CPU: " << static_cast<int>(summary.peakCpuPercent) << L"%\n\n"
               << L"Peak sampled VM physical RAM: " << summary.peakVmMemoryPercent << L"%\n"
               << L"Memory values are sampled private commit, not physical working-set RAM.\n"
               << (waitForKey ? L"Press any key to return to the menu.\n" : L"");
    if (waitForKey) _getch();
}

bool LaunchAndMonitor(Settings& settings, HANDLE driver, DWORD& activeRoot,
                      double& lastCpu, ULONGLONG& memoryMiB, DWORD& processCount,
                      std::wstring& status, bool waitForSummary = true)
{
    if (settings.targetCommand.empty()) {
        status = L"Set a command in the Command row first.";
        return false;
    }
    if (!driver || driver == INVALID_HANDLE_VALUE) {
        status = L"Cannot open \\\\.\\ForkGuard. Install and start the driver.";
        return false;
    }
    if (!SetDriverMaxChildren(driver, settings.maxActiveChildren)) {
        status = L"Could not send the child limit to the driver.";
        return false;
    }
    if (!SetDriverMaxTreeProcesses(driver, settings.maxTreeProcesses)) {
        status = L"Could not send the tree-wide process limit to the driver.";
        return false;
    }

    std::wstring guardError;
    ULONGLONG jobLimitBytes = 0;
    HANDLE guardedJob = CreateGuardedJob(settings.memoryLimitMiB, settings.vmMemoryLimitPercent,
        jobLimitBytes, guardError);
    if (!guardedJob) {
        status = guardError;
        return false;
    }

    PROCESS_INFORMATION process = {};
    if (!LaunchSuspended(settings.targetCommand, process)) {
        CloseHandle(guardedJob);
        status = L"CreateProcess failed. Error code: " + std::to_wstring(GetLastError());
        return false;
    }
    if (!AssignProcessToJobObject(guardedJob, process.hProcess)) {
        const DWORD code = GetLastError();
        TerminateProcess(process.hProcess, ERROR_ACCESS_DENIED);
        CloseHandle(process.hThread); CloseHandle(process.hProcess); CloseHandle(guardedJob);
        status = L"Could not place the target in its memory-guarded Job Object (error " + std::to_wstring(code) + L").";
        return false;
    }
    if (!SetDriverRoot(driver, process.dwProcessId)) {
        TerminateProcess(process.hProcess, ERROR_ACCESS_DENIED);
        CloseHandle(process.hThread); CloseHandle(process.hProcess); CloseHandle(guardedJob);
        status = L"The driver rejected the root PID; the test process was terminated.";
        return false;
    }
    if (ResumeThread(process.hThread) == static_cast<DWORD>(-1)) {
        TerminateProcess(process.hProcess, ERROR_PROCESS_ABORTED);
        ClearDriverRoot(driver);
        CloseHandle(process.hThread); CloseHandle(process.hProcess); CloseHandle(guardedJob);
        status = L"Could not resume the process.";
        return false;
    }

    activeRoot = process.dwProcessId;
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    status = L"Monitoring active. Job memory limit: "
        + std::to_wstring(jobLimitBytes / (1024ull * 1024ull)) + L" MiB; VM guard stops at "
        + std::to_wstring(settings.vmMemoryLimitPercent - 5) + L"%.";

    RunSummary summary;
    const ULONGLONG startTime = GetTickCount64();
    std::unordered_map<DWORD, ULONGLONG> previousCpu;
    ULONGLONG lastSample = GetTickCount64();
    ULONGLONG lastMemorySample = 0;
    ULONGLONG lastVmSample = 0;
    ULONGLONG highCpuMs = 0;
    ULONGLONG lastUi = 0;

    while (activeRoot != 0) {
        const ULONGLONG now = GetTickCount64();
        if (_kbhit() && _getch() == 27) {
            TerminateTree(activeRoot);
            status = L"Monitoring stopped with Esc; the process tree was terminated.";
            break;
        }

        FG_EVENT_BUFFER events = {};
        if (ReadDriverEvents(driver, events) && events.Count != 0) {
            const auto& event = events.Events[events.Count - 1];
            if (event.Kind == FgEventChildLimit) {
                status = L"Direct-child limit blocked PID " + std::to_wstring(event.ProcessId) + L".";
            } else if (event.Kind == FgEventTreeLimit) {
                status = L"Tree-wide process limit blocked PID " + std::to_wstring(event.ProcessId)
                    + L" at " + std::to_wstring(event.TreeProcessCount) + L" active processes.";
            } else {
                status = L"Driver could not track a new process (status "
                    + std::to_wstring(event.Status) + L"); stopping for safety.";
            }
            status += L" Terminating the monitored tree.";
            TerminateTree(activeRoot);
            break;
        }

        if (now - lastMemorySample >= 250) {
            const MemorySample memory = SampleTreePrivateMemory(activeRoot);
            memoryMiB = memory.treePrivateBytes / (1024ull * 1024ull);
            processCount = memory.processCount;
            summary.peakTreePrivateBytes = std::max<ULONGLONG>(summary.peakTreePrivateBytes, memory.treePrivateBytes);
            summary.peakRootPrivateBytes = std::max<ULONGLONG>(summary.peakRootPrivateBytes, memory.rootPrivateBytes);
            if (memory.largestProcessPrivateBytes > summary.peakSingleProcessPrivateBytes) {
                summary.peakSingleProcessPrivateBytes = memory.largestProcessPrivateBytes;
                summary.peakSingleProcessPid = memory.largestProcessPid;
            }
            lastMemorySample = now;
            const ULONGLONG memoryLimitBytes = static_cast<ULONGLONG>(settings.memoryLimitMiB) * 1024ull * 1024ull;
            if (memory.treePrivateBytes >= memoryLimitBytes) {
                status = L"Tree memory limit exceeded; terminating the monitored tree.";
                TerminateTree(activeRoot);
                break;
            }
        }

        if (now - lastVmSample >= 100) {
            DWORD vmMemoryPercent = 0; ULONGLONG totalBytes = 0, usedBytes = 0;
            if (!GetPhysicalMemory(vmMemoryPercent, totalBytes, usedBytes)) {
                status = L"Could not read VM RAM; terminating the monitored tree for safety.";
                TerminateTree(activeRoot);
                break;
            }
            summary.peakVmMemoryPercent = summary.peakVmMemoryPercent > vmMemoryPercent
                ? summary.peakVmMemoryPercent : vmMemoryPercent;
            lastVmSample = now;
            const DWORD stopPercent = settings.vmMemoryLimitPercent - 5;
            if (vmMemoryPercent >= stopPercent) {
                status = L"VM physical RAM reached the safety stop level (" + std::to_wstring(vmMemoryPercent)
                    + L"%); terminating the monitored tree before the configured "
                    + std::to_wstring(settings.vmMemoryLimitPercent) + L"% ceiling.";
                TerminateTree(activeRoot);
                break;
            }
        }

        if (now - lastSample >= 1000) {
            const ULONGLONG elapsed = now - lastSample;
            const CpuSample sample = SampleTreeCpu(activeRoot, previousCpu, elapsed);
            lastCpu = sample.percent;
            summary.peakCpuPercent = std::max<double>(summary.peakCpuPercent, sample.percent);
            processCount = sample.processCount;
            highCpuMs = sample.percent >= settings.cpuPercent ? highCpuMs + elapsed : 0;
            lastSample = now;
            if (highCpuMs >= static_cast<ULONGLONG>(settings.cpuWindowSeconds) * 1000) {
                status = L"Tree CPU limit exceeded for the configured window; terminating the tree.";
                TerminateTree(activeRoot);
                break;
            }
            if (sample.processCount == 0) {
                status = L"The monitored process tree exited.";
                break;
            }
        }
        if (now - lastUi >= 250) {
            Render(settings, 6, activeRoot, lastCpu, memoryMiB, processCount, status, true);
            lastUi = now;
        }
        Sleep(50);
    }

    TerminateTree(activeRoot);
    FG_RUN_STATS driverStats = {};
    bool driverStatsAvailable = false;
    for (unsigned attempt = 0; attempt < 60; ++attempt) {
        if (ReadDriverRunStats(driver, driverStats)) {
            driverStatsAvailable = true;
            if (driverStats.CurrentProcessCount == 0) break;
        }
        Sleep(50);
    }
    summary.durationMs = GetTickCount64() - startTime;
    if (driverStatsAvailable) {
        summary.totalProcessesCreated = driverStats.TotalProcessesCreated;
        summary.peakProcessCount = driverStats.PeakProcessCount;
        summary.childLimitRejections = driverStats.ChildLimitRejections;
        summary.treeLimitRejections = driverStats.TreeLimitRejections;
        summary.allocationFailures = driverStats.AllocationFailures;
        summary.processesStillActive = driverStats.CurrentProcessCount;
    }
    ClearDriverRoot(driver);
    activeRoot = 0;
    CloseHandle(guardedJob);
    ShowRunSummary(summary, status, driverStatsAvailable, waitForSummary);
    return true;
}

int RunMemoryProbe(DWORD requestedMiB)
{
    constexpr SIZE_T chunkSize = 8ull * 1024ull * 1024ull;
    std::vector<void*> allocations;
    const SIZE_T requestedBytes = static_cast<SIZE_T>(requestedMiB) * 1024ull * 1024ull;
    SIZE_T allocated = 0;
    while (allocated < requestedBytes) {
        const SIZE_T size = std::min<SIZE_T>(chunkSize, requestedBytes - allocated);
        void* block = VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!block) break;
        // Touch each page so the test exercises physical guest RAM as well as commit.
        volatile unsigned char* bytes = static_cast<volatile unsigned char*>(block);
        for (SIZE_T offset = 0; offset < size; offset += 4096) bytes[offset] = 0x5a;
        allocations.push_back(block);
        allocated += size;
    }
    std::wcout << L"Memory probe allocated " << (allocated / (1024ull * 1024ull))
               << L" MiB of committed/touched memory; allocation stopped at "
               << (allocated < requestedBytes ? L"the Windows memory/job limit." : L"the test bound.") << L"\n";
    std::wcout << L"Holding the bounded test allocation for 5 seconds so the RAM watchdog can sample it.\n";
    Sleep(5000);
    for (void* block : allocations) VirtualFree(block, 0, MEM_RELEASE);
    return 0;
}

int RunMemoryGuardSelfTest()
{
    wchar_t executable[MAX_PATH] = {};
    const DWORD length = GetModuleFileNameW(nullptr, executable, MAX_PATH);
    if (!length || length >= MAX_PATH) {
        std::wcerr << L"Could not resolve the controller executable path.\n";
        return 2;
    }
    Settings settings;
    settings.cpuPercent = 100;
    settings.cpuWindowSeconds = 60;
    settings.memoryLimitMiB = 2048;
    DWORD baselinePercent = 0;
    ULONGLONG totalBytes = 0, usedBytes = 0;
    if (!GetPhysicalMemory(baselinePercent, totalBytes, usedBytes)) {
        std::wcerr << L"Could not read the VM baseline memory for the safety test.\n";
        return 2;
    }
    // Exercise the watchdog ten points above today's baseline while staying at least
    // five points below that test ceiling. This keeps the diagnostic bounded.
    settings.vmMemoryLimitPercent = std::clamp<DWORD>(baselinePercent + 15, 50, 65);
    std::wcout << L"Memory guard test baseline: " << baselinePercent << L"%; temporary ceiling: "
               << settings.vmMemoryLimitPercent << L"%; stop: "
               << (settings.vmMemoryLimitPercent - 5) << L"%.\n";
    settings.targetCommand = L"\"" + std::wstring(executable) + L"\" --memory-probe 2048";
    HANDLE driver = OpenDriver();
    if (driver == INVALID_HANDLE_VALUE) {
        std::wcerr << L"Memory guard self-test requires the ForkGuard driver.\n";
        return 3;
    }
    DWORD activeRoot = 0, processCount = 0;
    double cpu = 0.0;
    ULONGLONG memoryMiB = 0;
    std::wstring status;
    const bool launched = LaunchAndMonitor(settings, driver, activeRoot, cpu, memoryMiB,
        processCount, status, false);
    CloseHandle(driver);
    return launched ? 0 : 4;
}

} // namespace

int wmain(int argc, wchar_t** argv)
{
    if (argc == 3 && _wcsicmp(argv[1], L"--memory-probe") == 0) {
        wchar_t* end = nullptr;
        const unsigned long requestedMiB = std::wcstoul(argv[2], &end, 10);
        if (!end || *end != L'\0' || requestedMiB == 0 || requestedMiB > 8192) return 2;
        return RunMemoryProbe(static_cast<DWORD>(requestedMiB));
    }
    if (argc == 2 && _wcsicmp(argv[1], L"--self-test-memory-guard") == 0)
        return RunMemoryGuardSelfTest();

    Settings settings;
    LoadSettings(settings);
    if (settings.targetCommand.empty()) {
        settings.targetCommand = DefaultForkBombCommand();
    }
    HANDLE driver = OpenDriver();
    const bool driverReady = driver != INVALID_HANDLE_VALUE;
    int selected = 0;
    DWORD activeRoot = 0;
    DWORD processCount = 0;
    double cpu = 0.0;
    ULONGLONG memoryMiB = 0;
    std::wstring status = driverReady ? L"Ready." : L"ForkGuard driver is not running.";

    while (true) {
        Render(settings, selected, activeRoot, cpu, memoryMiB, processCount, status, driverReady);
        const int key = _getch();
        int direction = 0;
        int command = key;
        if (key == 0 || key == 224) {
            command = _getch();
            if (command == 72) selected = (selected + 9) % 10;
            else if (command == 80) selected = (selected + 1) % 10;
            else if (command == 75) direction = -1;
            else if (command == 77) direction = 1;
            else if (command == 63) status = SaveSettings(settings) ? L"Settings saved." : L"Could not save settings.";
        } else if (key == 27) {
            break;
        } else if (key == 13) {
            if (selected == 6) EditCommand(settings);
            else if (selected == 7 && activeRoot == 0) {
                SaveSettings(settings);
                LaunchAndMonitor(settings, driver, activeRoot, cpu, memoryMiB, processCount, status);
            } else if (selected == 8) {
                status = SaveSettings(settings) ? L"Settings saved." : L"Could not save settings.";
            } else if (selected == 9) break;
        }

        if (direction != 0) {
            if (selected == 0) settings.cpuPercent = std::clamp(settings.cpuPercent + direction * 5, 1, 100);
            else if (selected == 1) settings.cpuWindowSeconds = std::clamp(settings.cpuWindowSeconds + direction, 1, 60);
            else if (selected == 2) {
                const LONG changed = static_cast<LONG>(settings.maxActiveChildren) + direction;
                settings.maxActiveChildren = static_cast<DWORD>(std::clamp<LONG>(changed, 1, 4096));
            } else if (selected == 3) {
                const LONG changed = static_cast<LONG>(settings.maxTreeProcesses) + direction;
                settings.maxTreeProcesses = static_cast<DWORD>(std::clamp<LONG>(changed, 1, 65536));
            } else if (selected == 4) {
                const LONG changed = static_cast<LONG>(settings.memoryLimitMiB) + direction * 64;
                settings.memoryLimitMiB = static_cast<DWORD>(std::clamp<LONG>(changed, 64, 65536));
            } else if (selected == 5) {
                const LONG changed = static_cast<LONG>(settings.vmMemoryLimitPercent) + direction;
                settings.vmMemoryLimitPercent = static_cast<DWORD>(std::clamp<LONG>(changed, 50, 95));
            }
            status = L"Setting changed. Press Enter on Save Settings.";
        }
    }

    SaveSettings(settings);
    if (activeRoot && driverReady) {
        TerminateTree(activeRoot);
        ClearDriverRoot(driver);
    }
    if (driverReady) CloseHandle(driver);
    return 0;
}

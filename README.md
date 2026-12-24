# ForkGuard

ForkGuard is an experimental Windows process-tree guard for an isolated Windows test VM.

## License

This repository uses a custom view-only notice in [`LICENSE`](LICENSE). It permits reading the project and grants no general rights to use, modify, compile, or redistribute it. GitHub's terms still permit viewing and forking a public repository through GitHub; the notice does not override those platform permissions.

## First implementation

- The KMDF control driver tracks only a root process launched by `forkguard` and descendants created after the root is registered.
- The driver counts active direct children for each tracked process. When a parent is already at its configured limit, the process-create callback rejects another child and records an event.
- The terminal app launches the configured command suspended, registers its PID with the driver, and then resumes it. This avoids a registration race at startup.
- The terminal app samples CPU time for the complete process tree. If normalized tree CPU remains over the configured limit for the configured window, it terminates the tree.
- When the driver rejects a child, the terminal app reads the event and terminates the monitored tree as well.
- CPU is normalized to total logical CPU capacity in the VM. The initial defaults are 90% for 2 seconds and two active direct children per parent. Values can be changed in the terminal UI.
- Temperatures and fan telemetry are intentionally outside this first version; the Hyper-V guest did not expose an ACPI thermal sensor.

The child limit is per parent, not a global process count. The initial value of two allows a small amount of branching in the selected test tree. It is not applied to unrelated Windows processes.

## Source layout

- `Source\Driver.c`, `Source\ForkGuardIoctl.h`, and `Source\main.cpp` contain the C/C++ source files.
- The KMDF driver project is `Source\Driver\ForkGuard\ForkGuard.vcxproj`.
- The controller project is `Source\App\ForkGuardCtl\ForkGuardCtl.vcxproj`.

## Build

Open `ForkGuard.sln` in Visual Studio 2022 and build the x64 configuration. `ForkGuardCtl` is a regular C++17 console application. The driver project targets SDK/WDK 10.0.26100.0. Install the matching Windows Driver Kit (WDK) and Visual Studio integration first.

The test build uses the MSBuild override `SpectreMitigation=false`; use this artifact only in an isolated test VM, not in production. The deployable test bundle and instructions are in `Ready\`.

`compile.ps1` builds and deploys to a running Hyper-V VM. Pass the target VM, guest destination, and DPAPI credential path explicitly:

```powershell
.\compile.ps1 -VmName 'ForkGuard-Test-VM' `
  -VmPackagePath 'C:\Users\Public\Desktop\Ready' `
  -CredentialPath 'C:\Path\To\vm-credential.xml'
```

## Run

The driver must be installed and running with administrator privileges before using the terminal app. The driver is a non-PnP KMDF control driver and is installed as a demand-start service; no INF is required. See `Ready\INSTRUCTIONS.txt` and `Ready\Install-ForkGuard.ps1`. Start `forkguard.exe`, confirm the driver is available, adjust settings if needed, and select **Launch and monitor**. If no command is saved, the app defaults to the unbounded `Ready\fork_bomb.cmd`; run it only in the disposable test VM. Settings are saved in `%LOCALAPPDATA%\ForkGuard\forkguard.ini`.

This is an initial implementation scaffold. Review the driver and its installation/signing package before loading it into the test VM.

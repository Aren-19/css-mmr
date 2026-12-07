# srcds_timer.ps1 -- keeps a srcds server on Windows running one frame per tick.
#
# srcds asks Windows for a 1 ms timer so it can wake up exactly once per tick.
# Windows 11 stops honouring that request once the server's window is hidden or
# covered (by the game, for example). The server then sleeps on the 15.6 ms system
# timer and at 100 tick runs some frames with one player command and some with two.
# Movement doesn't mind, but map events that run on the server clock (delayed
# outputs such as a booster's gravity reset) land on a different command each time,
# so the same inputs give a different run and replays desync.
#
# This tells Windows to always honour the server's timer request. It lasts until
# the server process exits, so run it every time the server starts. No admin rights
# needed, and nothing on the system is changed.
#
#   powershell -NoProfile -ExecutionPolicy Bypass -File srcds_timer.ps1
#
# Waits up to -WaitSeconds for srcds to start, then applies to every srcds running.

param([int]$WaitSeconds = 60)

Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class SrcdsTimer {
    [StructLayout(LayoutKind.Sequential)]
    struct PowerThrottling { public uint Version, ControlMask, StateMask; }

    const int ProcessPowerThrottling = 4;
    const uint ExecutionSpeed = 0x1, IgnoreTimerResolution = 0x4;
    const uint SetInformation = 0x0200, QueryInformation = 0x0400;

    [DllImport("kernel32.dll", SetLastError = true)]
    static extern IntPtr OpenProcess(uint access, bool inherit, int pid);
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool SetProcessInformation(IntPtr h, int cls, ref PowerThrottling info, int size);
    [DllImport("kernel32.dll")]
    static extern bool CloseHandle(IntPtr h);

    // Opt the process out of both throttles: its timer requests are always honoured
    // and it is never slowed down for running in the background.
    public static bool Apply(int pid) {
        IntPtr h = OpenProcess(SetInformation | QueryInformation, false, pid);
        if (h == IntPtr.Zero) return false;
        PowerThrottling s = new PowerThrottling();
        s.Version = 1;
        s.ControlMask = ExecutionSpeed | IgnoreTimerResolution;
        s.StateMask = 0;
        bool ok = SetProcessInformation(h, ProcessPowerThrottling, ref s, Marshal.SizeOf(s));
        CloseHandle(h);
        return ok;
    }
}
'@

$deadline = (Get-Date).AddSeconds($WaitSeconds)
do {
    $servers = @(Get-Process srcds_win64, srcds -ErrorAction SilentlyContinue)
    if ($servers.Count -gt 0) {
        Start-Sleep -Seconds 1   # let it get past startup
        foreach ($p in $servers) {
            if ([SrcdsTimer]::Apply($p.Id)) { Write-Host "srcds (pid $($p.Id)): timer fix applied" }
            else { Write-Host "srcds (pid $($p.Id)): could not apply the timer fix" }
        }
        exit 0
    }
    Start-Sleep -Milliseconds 500
} while ((Get-Date) -lt $deadline)

Write-Host "srcds did not start within $WaitSeconds s -- nothing to do"
exit 1

param(
    [int]$Wait = 0
)

# Bring the WSLg-owned QEMU window back even if it was minimized, buried, or
# placed partly off-screen by WSLg. WSLg keeps the SDL/QEMU process alive after
# its msrdc window is minimized or closed; without this helper the second
# run_qemu.bat reuse path would find the stale process and exit without showing
# any window.
Add-Type -AssemblyName System.Windows.Forms
Add-Type @'
using System;
using System.Runtime.InteropServices;
public class DeshabQWin {
    [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L, T, R, B; }
    [DllImport("user32.dll")] public static extern bool ShowWindowAsync(IntPtr hWnd, int nCmdShow);
    [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr hWnd);
    [DllImport("user32.dll")] public static extern bool BringWindowToTop(IntPtr hWnd);
    [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr hWnd, out RECT r);
    [DllImport("user32.dll")] public static extern bool MoveWindow(IntPtr hWnd, int x, int y, int w, int h, bool repaint);
    [DllImport("user32.dll")] public static extern bool SetWindowPos(IntPtr hWnd, IntPtr after, int x, int y, int cx, int cy, uint flags);
}
'@

$SW_RESTORE = 9
$HWND_TOPMOST = [IntPtr](-1)
$HWND_NOTOPMOST = [IntPtr](-2)
$SWP_NOSIZE = 0x0001
$SWP_NOMOVE = 0x0002
$SWP_SHOWWINDOW = 0x0040

$attempts = [Math]::Max(1, $Wait * 2)
for ($i = 0; $i -lt $attempts; $i++) {
    $p = Get-Process msrdc -ErrorAction SilentlyContinue |
        Where-Object { $_.MainWindowTitle -like '*QEMU*' -and $_.MainWindowHandle -ne 0 } |
        Select-Object -First 1
    if ($null -ne $p) {
        $h = $p.MainWindowHandle
        $r = New-Object DeshabQWin+RECT
        [DeshabQWin]::GetWindowRect($h, [ref]$r) | Out-Null
        $screen = [System.Windows.Forms.Screen]::PrimaryScreen.WorkingArea
        $off = ($r.L -lt 0) -or ($r.T -lt 0) -or ($r.R -gt $screen.Right) -or ($r.B -gt $screen.Bottom)
        if ($off) {
            $w = [Math]::Min([Math]::Max($r.R - $r.L, 640), $screen.Width - 80)
            $ht = [Math]::Min([Math]::Max($r.B - $r.T, 480), $screen.Height - 80)
            $x = $screen.Left + [int](($screen.Width - $w) / 2)
            $y = $screen.Top + [int](($screen.Height - $ht) / 2)
            [DeshabQWin]::MoveWindow($h, $x, $y, $w, $ht, $true) | Out-Null
        }
        # SW_RESTORE (9): un-minimize and activate; topmost briefly guarantees
        # the WSLg copy-mode window is raised even if foreground-steal is denied.
        [DeshabQWin]::ShowWindowAsync($h, $SW_RESTORE) | Out-Null
        [DeshabQWin]::SetWindowPos($h, $HWND_TOPMOST, 0, 0, 0, 0, $SWP_NOMOVE -bor $SWP_NOSIZE -bor $SWP_SHOWWINDOW) | Out-Null
        [DeshabQWin]::BringWindowToTop($h) | Out-Null
        [DeshabQWin]::SetForegroundWindow($h) | Out-Null
        [DeshabQWin]::SetWindowPos($h, $HWND_NOTOPMOST, 0, 0, 0, 0, $SWP_NOMOVE -bor $SWP_NOSIZE -bor $SWP_SHOWWINDOW) | Out-Null
        Write-Output "restored"
        exit 0
    }
    if ($i + 1 -lt $attempts) { Start-Sleep -Milliseconds 500 }
}
exit 1

# read-only probe: try OpenPrinter variants; probe DeleteForm rights with a nonexistent form name
$ErrorActionPreference = 'Stop'
Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;
public class FormDeleter2 {
    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    public struct PRINTER_DEFAULTS {
        public IntPtr pDatatype;
        public IntPtr pDevMode;
        public int DesiredAccess;
    }
    [DllImport("winspool.drv", CharSet = CharSet.Unicode, SetLastError = true)]
    public static extern bool OpenPrinterW(string pPrinterName, out IntPtr hPrinter, ref PRINTER_DEFAULTS pDefault);
    [DllImport("winspool.drv", CharSet = CharSet.Unicode, SetLastError = true)]
    public static extern bool OpenPrinterW(string pPrinterName, out IntPtr hPrinter, IntPtr pDefault);
    [DllImport("winspool.drv", CharSet = CharSet.Unicode, SetLastError = true)]
    public static extern bool ClosePrinter(IntPtr hPrinter);
    [DllImport("winspool.drv", CharSet = CharSet.Unicode, SetLastError = true)]
    public static extern bool DeleteFormW(IntPtr hPrinter, string pFormName);
}
"@
$probe = '___nonexistent_form_probe___'

# variant 1: IntPtr fields struct
$d = New-Object FormDeleter2+PRINTER_DEFAULTS
$d.pDatatype = [IntPtr]::Zero
$d.pDevMode = [IntPtr]::Zero
$d.DesiredAccess = 0xF000C
$h = [IntPtr]::Zero
$ok = [FormDeleter2]::OpenPrinterW('Epson LQ-730KII', [ref]$h, [ref]$d)
$err = [Runtime.InteropServices.Marshal]::GetLastWin32Error()
"variant1 (IntPtr struct, 0xF000C): ok=$ok err=$err"
if ($ok) {
    $dok = [FormDeleter2]::DeleteFormW($h, $probe)
    $derr = [Runtime.InteropServices.Marshal]::GetLastWin32Error()
    "  probe DeleteForm(nonexistent): ok=$dok err=$derr (1902/2 = rights OK; 5 = access denied)"
    [FormDeleter2]::ClosePrinter($h) | Out-Null
}

# variant 2: NULL pDefault
$h2 = [IntPtr]::Zero
$ok2 = [FormDeleter2]::OpenPrinterW('Epson LQ-730KII', [ref]$h2, [IntPtr]::Zero)
$err2 = [Runtime.InteropServices.Marshal]::GetLastWin32Error()
"variant2 (pDefault NULL): ok=$ok2 err=$err2"
if ($ok2) {
    $dok2 = [FormDeleter2]::DeleteFormW($h2, $probe)
    $derr2 = [Runtime.InteropServices.Marshal]::GetLastWin32Error()
    "  probe DeleteForm(nonexistent): ok=$dok2 err=$derr2"
    [FormDeleter2]::ClosePrinter($h2) | Out-Null
}

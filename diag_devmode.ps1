# PrtEasyServer devmode diagnostic (run as Administrator on the CLIENT)
# Bisects the PowerShell heap-corruption crash: Add-Type / OpenPrinter /
# DocumentProperties / buffer copy / SetPrinter(level 8) / SetPrinter(level 9).
# Read-only except SetPrinter at the very end. ASCII only.
$ErrorActionPreference = 'Continue'
$log = "$env:TEMP\PrtEasyServer_devmode_diag.log"
Remove-Item $log -Force -ErrorAction SilentlyContinue
function Log($m) { ("[{0}] {1}" -f (Get-Date -Format 'HH:mm:ss.fff'), $m) | Tee-Object -FilePath $log -Append }

Log ('PSVersion=' + $PSVersionTable.PSVersion.ToString())
try { Log ('CLR=' + $PSVersionTable.CLRVersion.ToString()) } catch {}
try { Log ('OS=' + (Get-WmiObject Win32_OperatingSystem).Caption) } catch {}

$printerName = 'TSC TTP-244 Pro'
$base = Split-Path -Parent $MyInvocation.MyCommand.Path
$zip  = Join-Path $base 'TSC TTP-244 Pro.zip'
if (-not (Test-Path -LiteralPath $zip)) {
    Log ('zip not found next to script: ' + $zip + ' - put this script beside the downloaded zip')
    pause
    exit 1
}
Log ('zip found: ' + $zip)

Log 'step1: Add-Type (compile C# interop)'
Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;
public static class PrtDiag {
    public struct PRINTER_DEFAULTS {
        public IntPtr pDatatype;
        public IntPtr pDevMode;
        public uint DesiredAccess;
    }
    [DllImport("winspool.drv", CharSet=CharSet.Unicode, SetLastError=true)]
    public static extern bool OpenPrinter(string pPrinterName, out IntPtr phPrinter, ref PRINTER_DEFAULTS pDefault);
    [DllImport("winspool.drv", SetLastError=true)]
    public static extern bool ClosePrinter(IntPtr hPrinter);
    [DllImport("winspool.drv", CharSet=CharSet.Unicode, SetLastError=true)]
    public static extern int DocumentProperties(IntPtr hWnd, IntPtr hPrinter, string pDeviceName, IntPtr pDevModeOutput, IntPtr pDevModeInput, int fMode);
    [DllImport("winspool.drv", SetLastError=true)]
    public static extern bool SetPrinter(IntPtr hPrinter, int level, IntPtr buffer, int command);
}
"@
Log 'step1 OK'

Log 'step2: OpenPrinter PRINTER_ALL_ACCESS'
$hPrinter = [IntPtr]::Zero
$defaults = New-Object PrtDiag+PRINTER_DEFAULTS
$defaults.DesiredAccess = 0xF000C
$opened = [PrtDiag]::OpenPrinter($printerName, [ref]$hPrinter, [ref]$defaults)
Log ('step2 OpenPrinter=' + $opened + ' handle=' + $hPrinter)
if (-not $opened) { Log 'cannot open queue; is it installed? stop here'; pause; exit 1 }

try {
    Log 'step3: DocumentProperties size query'
    $required = [PrtDiag]::DocumentProperties([IntPtr]::Zero, $hPrinter, $printerName, [IntPtr]::Zero, [IntPtr]::Zero, 0)
    Log ('step3 required bytes=' + $required)
} catch { Log ('step3 exception: ' + $_.Exception.Message) }

Log 'step4: expand zip to find printer_devmode.bin'
$tempRoot = Join-Path $env:TEMP ('PrtDiag_' + [IO.Path]::GetRandomFileName())
try {
    Add-Type -AssemblyName System.IO.Compression.FileSystem -ErrorAction SilentlyContinue
    [IO.Compression.ZipFile]::ExtractToDirectory($zip, $tempRoot)
    $dmPath = Join-Path $tempRoot 'printer_devmode.bin'
    if (-not (Test-Path -LiteralPath $dmPath)) {
        $dmPath = Get-ChildItem $tempRoot -Recurse -Filter 'printer_devmode.bin' | Select-Object -First 1 -ExpandProperty FullName
    }
    Log ('step4 devmode file=' + $dmPath)
    if ($dmPath) {
        $bytes = [IO.File]::ReadAllBytes($dmPath)
        $dmSize = [BitConverter]::ToUInt16($bytes, 68)
        $dmExtra = [BitConverter]::ToUInt16($bytes, 70)
        Log ('step4 size=' + $bytes.Length + ' dmSize=' + $dmSize + ' dmExtra=' + $dmExtra)
        Log 'step5: AllocHGlobal + Marshal.Copy'
        $dmBuffer = [Runtime.InteropServices.Marshal]::AllocHGlobal($bytes.Length)
        [Runtime.InteropServices.Marshal]::Copy($bytes, 0, $dmBuffer, $bytes.Length)
        $infoBuffer = [Runtime.InteropServices.Marshal]::AllocHGlobal([IntPtr]::Size * 2)
        [Runtime.InteropServices.Marshal]::WriteInt32($infoBuffer, 0, 0)
        [Runtime.InteropServices.Marshal]::WriteIntPtr($infoBuffer, [IntPtr]::Size, $dmBuffer)
        Log ('step5 OK (required=' + $required + ' payload=' + $bytes.Length + ')')
        if ($required -eq $bytes.Length) {
            Log 'step6: SetPrinter level 8 (global defaults)'
            $ok8 = [PrtDiag]::SetPrinter($hPrinter, 8, $infoBuffer, 0)
            Log ('step6 SetPrinter8=' + $ok8)
            Log 'step7: SetPrinter level 9 (per-user defaults)'
            $ok9 = [PrtDiag]::SetPrinter($hPrinter, 9, $infoBuffer, 0)
            Log ('step7 SetPrinter9=' + $ok9)
        } else {
            Log 'step6/7 skipped: size mismatch'
        }
        [Runtime.InteropServices.Marshal]::FreeHGlobal($infoBuffer)
        [Runtime.InteropServices.Marshal]::FreeHGlobal($dmBuffer)
        Log 'step8: cleanup OK'
    }
} catch { Log ('exception: ' + $_.Exception.Message) }

try { [PrtDiag]::ClosePrinter($hPrinter) | Out-Null } catch {}
Remove-Item $tempRoot -Recurse -Force -ErrorAction SilentlyContinue
Log 'diag finished'
Write-Host ''
Write-Host ('Done. Send back: ' + $log) -ForegroundColor Green
pause

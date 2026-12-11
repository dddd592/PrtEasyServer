# -*- coding: utf-8 -*-
"""Generate cleanup_client_forms.ps1: remove junk forms from polluted clients."""
import winreg

k = winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, r"SYSTEM\CurrentControlSet\Control\Print\Forms",
                   0, winreg.KEY_READ | winreg.KEY_WOW64_64KEY)
junk = []
i = 0
while True:
    try:
        name, _v, _t = winreg.EnumValue(k, i)
        if name.lower() != "test":
            junk.append(name)
        i += 1
    except OSError:
        break
winreg.CloseKey(k)

names_literal = "\n".join("    '{}'".format(n.replace("'", "''")) for n in junk)

script = r'''# 一次性清理客户端上被旧驱动包复制过去的多余打印纸格式。
# 用法: powershell -ExecutionPolicy Bypass -File cleanup_client_forms.ps1 [-PrinterName "Epson LQ-730KII"]
# 只删除下面名单里的表单，名单之外的（包括客户端自己建的）一概不动。
param($PrinterName = "Epson LQ-730KII")

$ErrorActionPreference = 'Continue'

Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;
public class FormDeleter {
    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    public struct PRINTER_DEFAULTS {
        public IntPtr pDatatype;   // IntPtr, not string: string marshaling here sent a garbage pointer and failed with 1804
        public IntPtr pDevMode;
        public int DesiredAccess;
    }
    [DllImport("winspool.drv", CharSet = CharSet.Unicode, SetLastError = true)]
    public static extern bool OpenPrinterW(string pPrinterName, out IntPtr hPrinter, ref PRINTER_DEFAULTS pDefault);
    [DllImport("winspool.drv", CharSet = CharSet.Unicode, SetLastError = true)]
    public static extern bool ClosePrinter(IntPtr hPrinter);
    [DllImport("winspool.drv", CharSet = CharSet.Unicode, SetLastError = true)]
    public static extern bool DeleteFormW(IntPtr hPrinter, string pFormName);
}
"@

# 需要删除的多余表单（服务端 136 个非内置表单里除 test 外的全部）
$junkForms = @(
__NAMES__
)

$PRINTER_ALL_ACCESS = 0xF000C
$defaults = New-Object FormDeleter+PRINTER_DEFAULTS
$defaults.pDatatype = [IntPtr]::Zero
$defaults.pDevMode = [IntPtr]::Zero
$defaults.DesiredAccess = $PRINTER_ALL_ACCESS

$h = [IntPtr]::Zero
if (-not [FormDeleter]::OpenPrinterW($PrinterName, [ref]$h, [ref]$defaults)) {
    Write-Host "OpenPrinter 失败: $PrinterName (错误码 $([Runtime.InteropServices.Marshal]::GetLastWin32Error()))"
    Write-Host "请确认打印机名是否正确，以及是否以管理员身份运行。"
    Read-Host '按回车键关闭窗口' | Out-Null
    exit 1
}

$deleted = 0; $missing = 0; $failed = 0
foreach ($name in $junkForms) {
    if ([FormDeleter]::DeleteFormW($h, $name)) {
        $deleted++
    } else {
        $err = [Runtime.InteropServices.Marshal]::GetLastWin32Error()
        if ($err -eq 2 -or $err -eq 1902) { $missing++ } else { $failed++; Write-Host "  删除失败: [$name] 错误码 $err" }
    }
}
[FormDeleter]::ClosePrinter($h) | Out-Null
Write-Host "完成: 删除 $deleted 个, 本来就没有 $missing 个, 失败 $failed 个"
Read-Host '按回车键关闭窗口' | Out-Null
'''

script = script.replace("__NAMES__", names_literal)
with open("cleanup_client_forms.ps1", "w", encoding="utf-8-sig") as f:
    f.write(script)
print("written cleanup_client_forms.ps1 with", len(junk), "junk form names")

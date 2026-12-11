# 一次性清理客户端上被旧驱动包复制过去的多余打印纸格式。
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
    ' 10x15in'
    ' 114x162mm'
    ' 120x176mm'
    ' 12x16in'
    ' 13x22in'
    ' 142x205mm'
    ' 16x20in'
    ' 17x24in'
    ' 18x22in'
    ' 20x30in'
    ' 215x345mm'
    ' 250x353mm'
    ' 257x364mm'
    ' 300x900mm'
    ' 30x40in'
    ' 324x458mm'
    ' 353x500mm'
    ' 364x515mm'
    ' 458x648mm'
    ' 500x707mm'
    ' 515x728mm'
    ' 648x917mm'
    ' 707x1000mm'
    ' 917x1297mm'
    ' 98x148mm'
    '10x15in'
    '114x162mm'
    '120x176mm'
    '12x16in'
    '13x22in'
    '142x205mm'
    '16x20in'
    '17x24in'
    '18x22in'
    '20x30in'
    '215x345mm'
    '250x353mm'
    '257x364mm'
    '300x900mm'
    '30x40in'
    '324x458mm'
    '353x500mm'
    '364x515mm'
    '458x648mm'
    '500x707mm'
    '515x728mm'
    '648x917mm'
    '707x1000mm'
    '917x1297mm'
    '98x148mm'
    'A1'
    'SRA3 (320 x 450mm)'
    'A4 Cover (223 x 297mm)'
    '4 x 6"'
    '5 x 7"'
    '8 x 10"'
    '8.46 x 12.4"'
    '11 x 15"'
    '12 x 18"'
    '126x192'
    '13x18'
    '13x19'
    'Japanese Envelope Chou #3'
    '16K (194 x 267mm)'
    '16K (195 x 270mm)'
    '8K (267 x 388mm)'
    '8K (270 x 390mm)'
    '自定义1'
    '自定义2'
    '自定义3'
    '自定义4'
    '自定义5'
    '自定义6'
    '自定义7'
    '自定义8'
    '自定义9'
    '自定义10'
    '自定义11'
    '自定义12'
    '自定义13'
    '自定义14'
    '自定义15'
    '自定义16'
    '自定义17'
    '自定义18'
    '自定义19'
    '自定义20'
    '对折纸'
    'Envelope Monarch'
    'KANBAN S'
    'KANBAN'
    'KANBAN L'
    'GENPIN'
    'GENPIN L'
    '4x6"'
    '3号西式长信封(235x120mm)'
    'SRA3'
    '5x7"'
    '8x10"'
    '8.46x12.4"'
    '11x15"'
    '226x310mm'
    '310x432mm'
    '12x18"'
    '12x19"'
    '12.6x19.2"'
    '13x18"'
    '13x19"'
    '8开(267x388mm)'
    '16开(194x267mm)'
    '8开(270x390mm)'
    '16开(195x270mm)'
    'A4封页'
    '3号西式信封(98x148mm)'
    '4号西式信封(105x235mm)'
    '长尺寸纸张(297x900mm)'
    '长尺寸纸张A'
    '长尺寸纸张Ax3'
    '长尺寸纸张Ax4'
    '长尺寸纸张B'
    '长尺寸纸张Bx3'
    '长尺寸纸张Bx4'
    '信纸 Fanfold 8 1/2 x 11 英寸'
    'A4 Fanfold 210 毫米 x 11 2/3 英寸'
    'Fanfold 210 x 305 毫米'
    '卡片 148 x 105 毫米'
    '复写 3 1/3 x 4 英寸'
    '复写 7 4/5 x 4 5/7 英寸'
    '复写 9 x 5 英寸'
    '复写 9.5 x 3 2/3 英寸'
    '复写 9.5 x 4 英寸'
    '复写 9.5 x 5 英寸'
    '复写 9.5 x 5.5 英寸'
    '复写 9.5 x 6 英寸'
    '复写 9.5 x 11 英寸'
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

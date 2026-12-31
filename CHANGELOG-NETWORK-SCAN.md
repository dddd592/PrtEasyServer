# 变更说明：网络扫描功能（方案①网页扫描）

- **日期**：2026-12-31
- **版本**：v2.4.0-win64（同一版本号内新增功能）
- **状态**：已编译通过，deploy 包与 GitHub Release 已同步

---

## 一、功能概述

为带扫描功能的打印机（一体机/MFP 或独立扫描仪）提供**零安装的网页扫描**：局域网内任意电脑（含手机浏览器）打开服务器网页即可扫描，无需安装任何客户端软件。

**用户操作路径**：

1. 服务器本机 USB 接扫描仪/一体机并装好驱动（驱动自带 WIA 接口即可）
2. 客户端浏览器打开 `http://<服务器IP>/` → 首页顶部新增 **「扫描（网络扫描器）」** 按钮
3. 扫描页选择：扫描仪（多台时下拉）、分辨率（150/300/600 DPI）、颜色模式（彩色/灰度/黑白）、进纸方式（平板/ADF 进纸器）
4. 点「开始扫描」→ 完成后**自动下载**：单页 → JPG；多页 → 合并为一个 PDF

## 二、新增 HTTP 接口

| 路由 | 方法 | 说明 | 鉴权 |
|---|---|---|---|
| `/scan` | GET | 扫描页面（独立 HTML，三语） | 无（页面本身） |
| `/api/scanners` | GET | 本机扫描仪列表（JSON：id/name） | 复用 `X-Print-Token`（print_api_token） |
| `/api/scan?device=&dpi=&color=&duplex=` | POST | 执行扫描；单页返回 `image/jpeg`，多页返回 `application/pdf` | 同上 |

> 注意：扫描 API 与打印 API 使用**同一个** `print_api_token`，配置一处生效两处。

## 三、技术实现

| 项 | 方案 |
|---|---|
| 扫描仪枚举/出图 | WIA COM（`IWiaDevMgr` 枚举 + `CreateDevice`；`IWiaItem::EnumChildItems` 定位平板/进纸器子项） |
| 数据传输 | `IWiaDataTransfer::idtGetData`（`TYMED_HGLOBAL` 拿内存 DIB） |
| JPEG 编码 | WIC（`Windowscodecs`），DIB → JPEG，无外部依赖 |
| 多页 PDF | 自研 `BuildPdfFromJpegs`：JPEG 文件直嵌 PDF 对象流（无重编码、无质量损失、无第三方库） |
| COM 管理 | scanner.cpp 内置轻量 `ComPtr`（含移动语义） |

**WIA 属性常量**（取 WiaDef.h 字面值，避免枚举名跨头文件差异）：
- `WIA_DIP_DEV_TYPE = 2`（`StiDeviceTypeScanner = 1`）
- `WIA_DPS_DOCUMENT_HANDLING_SELECT = 3088`（feeder=1 / flatbed=2）
- `WIA_IPS_CUR_INTENT = 6146`（color=1 / gray=2 / text=4）
- `WIA_IPS_XRES / YRES = 6147 / 6148`
- `WIA_IPA_ITEM_CATEGORY = 4125`（GUID 比较 `WIA_CATEGORY_FLATBED` / `WIA_CATEGORY_FEEDER`）

## 四、文件清单

**新增**
- `src/scanner.h` / `src/scanner.cpp` — WIA 枚举、扫描、JPEG 编码、PDF 合成

**修改**
- `src/printer_server.h` — 新增 `RenderScanPage()` 等声明 + `#include "scanner.h"`
- `src/printer_server.cpp` — 3 个新路由 + `RenderScanPage()` + 主页 hero 区扫描入口 + 辅助函数 `GetQueryParam`
- `src/localization.cpp` — 三语新增 `web_scan_link`（主页扫描按钮文案；扫描页文案内联在页面渲染里）
- `build/language/{en,tw,zh-cn}.txt` — 同步 `web_scan_link`
- `build-windows10.cmd` — 源文件加 `scanner.cpp`；链接库加 `WiaGuid.lib`、`Oleaut32.lib`、`Windowscodecs.lib`

## 五、兼容性与依赖

- **系统要求**：Windows 7+（WIA 2.0 内置），无需额外运行库
- **新链接库**：`WiaGuid.lib`（IID/CLSID 外部符号）、`Oleaut32.lib`（BSTR）、`Windowscodecs.lib`（WIC）——均为系统内置，部署包体积基本不变
- **既有功能零改动**：打印、驱动分发、批量安装、日志等路径未触碰；旧 .bat / 非扫描路由行为不变

## 六、已知限制与后续待办

1. **ADF 多页暂只扫第一页**：当前为单次 `idtGetData` 传输，进纸器一次只出一张。完整"一叠纸自动扫成多页 PDF"需改 banded data 循环逐页拉取（后续待办）。
2. 扫描参数仅常用档位（150/300/600 DPI、三色模式、平板/ADF）；高级参数（亮度/对比度/去网纹等）未暴露。
3. 扫描在服务端同步执行，大图 600dpi 彩色耗时较长，页面等待期间无法取消（刷新页面即可放弃）。

## 七、产物与同步状态

| 位置 | 状态 |
|---|---|
| `build\PrtEasyServer-Custom.exe`（1,308,160 字节，11:29） | ✅ 本次构建 |
| `deploy\PrtEasyServer-v2.4.0-win64.zip` | ✅ 已替换 EXE + 三语文件，完整性校验通过 |
| GitHub Release（v2.4.0.0） | ✅ 资产已同步，下载链接不变 |

> `PrtEasyServer-DevmodeApply.exe` 本次无改动。

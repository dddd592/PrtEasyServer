# -*- coding: utf-8 -*-
"""Diagnose EnumForms output for a printer: name, flags, size; cross-ref registry."""
import ctypes
import ctypes.wintypes as wt
import winreg
import sys

winspool = ctypes.WinDLL("winspool.drv")

class FORM_INFO_1W(ctypes.Structure):
    _fields_ = [
        ("Flags", wt.DWORD),
        ("pName", ctypes.c_wchar_p),
        ("Size", wt.SIZEL),
        ("ImageableArea", wt.RECTL),
    ]

def enum_forms(printer):
    h = wt.HANDLE()
    PRINTER_ACCESS_USE = 0x0008
    d = (wt.DWORD(0), wt.DWORD(0), ctypes.c_wchar_p(printer), wt.DWORD(PRINTER_ACCESS_USE))
    # PRINTER_DEFAULTSW: pDatatype, pDevMode, DesiredAccess
    class PRINTER_DEFAULTSW(ctypes.Structure):
        _fields_ = [("pDatatype", ctypes.c_wchar_p), ("pDevMode", wt.LPVOID), ("DesiredAccess", wt.DWORD)]
    pd = PRINTER_DEFAULTSW(None, None, PRINTER_ACCESS_USE)
    if not winspool.OpenPrinterW(ctypes.c_wchar_p(printer), ctypes.byref(h), ctypes.byref(pd)):
        print("OpenPrinter failed", ctypes.get_last_error())
        return []
    needed = wt.DWORD(0); returned = wt.DWORD(0)
    winspool.EnumFormsW(h, 1, None, 0, ctypes.byref(needed), ctypes.byref(returned))
    buf = ctypes.create_string_buffer(needed.value)
    ok = winspool.EnumFormsW(h, 1, buf, needed.value, ctypes.byref(needed), ctypes.byref(returned))
    winspool.ClosePrinter(h)
    if not ok:
        print("EnumForms failed", ctypes.get_last_error())
        return []
    forms = (FORM_INFO_1W * returned.value).from_buffer_copy(buf)
    return list(forms)

def registry_form_names():
    names = set()
    for path in [r"SYSTEM\CurrentControlSet\Control\Print\Forms"]:
        try:
            k = winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, path, 0, winreg.KEY_READ | winreg.KEY_WOW64_64KEY)
        except OSError:
            continue
        i = 0
        while True:
            try:
                name, _val, _t = winreg.EnumValue(k, i)
                names.add(name)
                i += 1
            except OSError:
                break
        winreg.CloseKey(k)
    return names

if __name__ == "__main__":
    printer = sys.argv[1]
    reg = registry_form_names()
    forms = enum_forms(printer)
    builtin_flag = 0x1
    print(f"total enum = {len(forms)}, registry custom = {len(reg)}")
    print("--- enum forms (name | flags | size mm) ---")
    for f in forms:
        wmm = f.Size.cx / 10.0 / 100  # 0.001mm
        hmm = f.Size.cy / 10.0 / 100
        inreg = "REG" if f.pName in reg else "   "
        builtin = "BUILTIN" if (f.Flags & builtin_flag) else "       "
        print(f"{inreg} {builtin} flags=0x{f.Flags:08X} {wmm:.1f}x{hmm:.1f}mm  {f.pName}")

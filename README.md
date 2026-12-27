gma900-wddm
==========================================================

A project to get Aero running on the Intel 915G / 915GM / 910GML.

Follow the development: https://x.com/_avaice

<img width="1024" height="768" alt="image" src="https://github.com/user-attachments/assets/2ec994c0-5765-4130-b263-57b226282e4c" />



Disclaimer
----------
This is a personal hobby project. It is not a product of Intel or
Microsoft.
It can cause blue screens, GPU hangs or a black screen.
Please do not try it on a PC you still use for real work (though I doubt
anyone still uses one of these as their main machine).


Status
------
Tested on one 915GM laptop (PC Koubou CL509 IN-GT, Windows 7 SP1 x86,
1024x768 panel, CPU swapped for a Pentium M). The following work:
- Aero Glass
- Window rendering
- Taskbar
- Start menu

Not done / known problems:
  - Resume from sleep
  - Window moves and animations can be choppy
  - No hardware video decoding
  - No external monitor output, no resolution changes
  - Windows 7 32-bit only; 64-bit is not supported


Requirements
------------
  - Intel 915G / 915GM / 910GML (PCI 8086:2582 or 8086:2592)
  - Windows 7 SP1 32-bit
  - Building requires the Windows Driver Kit 7.1.0 (7600.16385.1)
    - It does not have to be the 915 machine; building on Windows 11 works


Build
-----
1. Extract the source to a folder without spaces or brackets
   (for example C:\gma9).
2. Double-click Start.bat (running Build.cmd directly does the same).
   The WDK is looked for in C:\WinDDK\7600.16385.1. If it is somewhere
   else, set the environment variable GMA9_WDK. To skip the timestamp
   server when signing, set GMA9_OFFLINE=1.
3. On success the "package" folder opens. It contains gma9kmd.sys,
   gma9umd.dll, gma9.inf, gma9.cat and a test certificate (gma9test.cer).
   On failure, Build.log opens.


Install
-------
1. Create a restore point (a disk image is better if you can).
2. Enable test signing in an administrator command prompt, then reboot:
       bcdedit /set testsigning on
3. In the package folder, trust the test certificate (as administrator):
       certutil -addstore root gma9test.cer
       certutil -addstore trustedpublisher gma9test.cer
4. Copy the whole package folder to the 915 machine. In Device Manager,
   open the display adapter and choose "Update Driver Software" ->
   "Browse my computer for driver software" -> "Let me pick from a list"
   -> "Have Disk", then select gma9.inf.
5. Reboot and choose a Windows 7 Aero theme in Personalize.

Note: 32-bit Windows 7 can also load unsigned kernel drivers, so the
driver may work without test mode, but this has not been tested yet.


If something goes wrong
-----------------------
Black screen or Windows does not start:
  1. Press F8 at startup and choose "Safe Mode"
     (gma9 is not loaded in Safe Mode).
  2. Device Manager -> Display adapters -> gma9 -> "Uninstall", and check
     "Delete the driver software for this device".
  3. Reboot.

The desktop appears but 3D / Aero is unstable:
  In Safe Mode, double-click Restore2D.reg and reboot.
  The driver then runs in 2D only (Windows 7 Basic).
  To turn 3D back on, use Enable3D.reg.


Files
-----
  src\kmd       kernel-mode miniport driver (gma9kmd.sys)
  src\umd       Direct3D 9 user-mode driver (gma9umd.dll)
  src\shader    pixel shader translator, vertex shader interpreter
  src\inf       installation INF (x86 only)
  src\tools     gma9info.exe and packaging scripts


CONTRIBUTING
------------
Pull requests are not accepted, but bug reports and suggestions are
welcome as Issues (for example "with this change, XX started working").


Credits
-------
Register and command definitions follow the Mesa i915 driver.
src\third_party\mesa\i915_reg.h is included under its MIT license
(Copyright 2003 VMware, Inc.).

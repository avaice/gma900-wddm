@echo off
setlocal
set "K=HKLM\SYSTEM\CurrentControlSet\Services\gma9kmd"
echo ==== gma9 driver and overrides ====
for %%I in (ImagePath Force2D ChildAcpi ChildCount ChildVot ChildHpd IrqAtStart HardwareCursor) do (
  reg query "%K%" /v %%I 2>nul || echo %%I unset
)
echo ==== User mode DLL and recent graphics assessment ====
powershell.exe -NoProfile -Command "$f=$env:windir+'\System32\gma9umd.dll'; if(Test-Path $f){Get-Item $f | Format-List Name,Length,LastWriteTime; (Get-Item $f).VersionInfo.FileVersion}else{'gma9umd.dll missing'}; $l=$env:windir+'\Performance\WinSAT\winsat.log'; if(Test-Path $l){Get-Content $l | Select-Object -Last 100 | Select-String 'dx9misc|DWM Assessment|aborting assessment|no DX9|mfmedia Assessment|exit value|HRESULT'}"
echo ==== LastLog ====
powershell.exe -NoProfile -Command "$k=Get-ItemProperty 'HKLM:\SYSTEM\CurrentControlSet\Services\gma9kmd'; $k.LastLog; Write-Output '==== PrevLog (previous boot) ===='; if ($k.PrevLog) { $k.PrevLog } else { Write-Output 'none' }; Write-Output '==== BootTrace ===='; if ($k.BootTrace) { $k.BootTrace } else { Write-Output 'no snapshot' }; (Get-Item ($env:windir+'\System32\drivers\gma9kmd.sys')).VersionInfo.FileVersion"
echo ==== UMD log (last 120 lines) ====
powershell.exe -NoProfile -Command "$f=$env:ProgramData+'\gma9umd.log'; if(Test-Path $f){Get-Content $f | Select-Object -Last 120}else{'no UMD log'}"
echo ==== UMD resources and copies (last 700) ====
powershell.exe -NoProfile -Command "$f=$env:ProgramData+'\gma9umd.log'; if(Test-Path $f){Get-Content $f | Where-Object { $_ -match 'CreateResource|OpenResource|Lock hr|Blt hr|CreateDevice|failed|wdraw|  fp |  decl |  w[0-9]:' } | Select-Object -Last 700}else{'no UMD log'}"
echo ==== Texture dumps ====
powershell.exe -NoProfile -Command "$d=$env:ProgramData+'\gma9dump'; if(Test-Path $d){Get-ChildItem $d | ForEach-Object { '{0} {1}' -f $_.Name,$_.Length }}else{'none'}"
echo ==== Saved shaders ====
powershell.exe -NoProfile -Command "$d=$env:ProgramData+'\gma9shaders'; if(Test-Path $d){$f=Get-ChildItem $d; '{0} files in {1}' -f $f.Count,$d}else{'none'}"
echo ==== Intel 915GM device status ====
powershell.exe -NoProfile -Command "Get-WmiObject Win32_PnPEntity | Where-Object { $_.DeviceID -like 'PCI\VEN_8086&DEV_2592*' } | Format-List Name,Service,ConfigManagerErrorCode,Status"
echo ==== Recent stop codes and display events ====
powershell.exe -NoProfile -Command "$ErrorActionPreference='SilentlyContinue'; Get-WinEvent -FilterHashtable @{LogName='System';Id=41,1001,4101,6008} -MaxEvents 12 | ForEach-Object { $v=''; if ($_.Id -eq 1001 -or $_.Id -eq 41) { $v=$_.Properties[0].Value }; '{0:yyyy-MM-dd HH:mm:ss} ID={1} {2} {3}' -f $_.TimeCreated,$_.Id,$_.ProviderName,$v }"
echo ==== Recent x86 dump headers ====
powershell.exe -NoProfile -Command "$ErrorActionPreference='SilentlyContinue'; Get-ChildItem ($env:windir+'\Minidump\*.dmp') | Sort-Object LastWriteTime -Descending | Select-Object -First 4 | ForEach-Object { $f=$_; $f.Name; $f.LastWriteTime.ToString('yyyy-MM-dd HH:mm:ss'); $r=$null; try { $r=[IO.File]::OpenRead($f.FullName); $b=New-Object byte[] 64; if (($r.Read($b,0,64) -eq 64) -and ([Text.Encoding]::ASCII.GetString($b,0,8) -eq 'PAGEDUMP')) { 'STOP and arguments'; 40,44,48,52,56 | ForEach-Object { '0x{0:X8}' -f [BitConverter]::ToUInt32($b,$_) } } } catch { 'Header unavailable' } finally { if ($r) { $r.Close() } } }"
endlocal

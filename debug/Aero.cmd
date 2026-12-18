@echo off
setlocal EnableExtensions DisableDelayedExpansion
set "AERO_FILE=%~f0"
set "AERO_LOG=%~dp0gma9-aero-%RANDOM%.txt"
> "%AERO_LOG%" echo gma9 DWM - %DATE% %TIME%
if errorlevel 1 (
 echo Extract this file to a writable folder.
 pause
 exit /b 1
)
cd /d "%SystemRoot%\System32"
echo Checking desktop flags and D3D10.1. No rendering.
powershell.exe -NoProfile -NonInteractive -Command "$ErrorActionPreference='Stop';try{$t=[IO.File]::ReadAllText($env:AERO_FILE);Add-Type -TypeDefinition ($t.Substring($t.LastIndexOf('// CSharp start'))) -Language CSharp;[AeroProbe]::Run()}catch{[IO.File]::AppendAllText($env:AERO_LOG,($_ | Out-String));exit 1}"
>> "%AERO_LOG%" echo Worker exit = %ERRORLEVEL%
start "" notepad.exe "%AERO_LOG%"
exit /b
// CSharp start
using System;
using System.Diagnostics;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
public static class AeroProbe{
 static void Log(string s){File.AppendAllText(Environment.GetEnvironmentVariable("AERO_LOG"),s+Environment.NewLine,Encoding.ASCII);}
 static string H(int x){return "0x"+x.ToString("X8");}
 [DllImport("user32.dll",ExactSpelling=true)] static extern bool EnumDisplayDevicesW(IntPtr root,int i,IntPtr info,int flags);
 [DllImport("dwmapi.dll")] static extern int DwmIsCompositionEnabled(out int enabled);
 [DllImport("dxgi.dll")] static extern int CreateDXGIFactory(ref Guid iid,out IntPtr factory);
 [DllImport("d3d10_1.dll")] static extern int D3D10CreateDevice1(IntPtr adapter,int type,IntPtr software,int flags,int level,int sdk,out IntPtr device);
 [DllImport("kernel32.dll",CharSet=CharSet.Unicode)] static extern IntPtr GetModuleHandle(string name);
 [UnmanagedFunctionPointer(CallingConvention.StdCall)] delegate int EnumFn(IntPtr self,int index,out IntPtr adapter);
 static bool Loaded(string n){return GetModuleHandle(n)!=IntPtr.Zero;}
 static bool Try(IntPtr a,int level,int flags){
  IntPtr d;
  Log("Creating level="+H(level)+" flags="+H(flags));
  int hr=D3D10CreateDevice1(a,0,IntPtr.Zero,flags,level,32,out d);
  Log("hr="+H(hr)+" device="+(d!=IntPtr.Zero)+" level9="+Loaded("d3d10level9.dll")+" umd="+Loaded("gma9umd.dll"));
  if(hr<0||d==IntPtr.Zero)return false;
  Marshal.Release(d);
  Log("Released OK");
  return true;
 }
 public static void Run(){
  Log("OS="+Environment.OSVersion.Version+" bits="+IntPtr.Size*8);
  if(IntPtr.Size!=4)return;
  foreach(string n in new string[]{"gma9umd.dll",@"drivers\gma9kmd.sys","dwmcore.dll","dxgi.dll","d3d10_1.dll","d3d10level9.dll","d3d11.dll"}){
   string p=Path.Combine(Environment.SystemDirectory,n);
   Log(n+" "+(File.Exists(p)?FileVersionInfo.GetVersionInfo(p).FileVersion:"absent"));
  }
  int enabled;
  int status=DwmIsCompositionEnabled(out enabled);
  Log("Composition="+enabled+" hr="+H(status));
  IntPtr info=Marshal.AllocHGlobal(840);
  int active=0;
  try{
   for(int i=0;i<64;i++){
    Marshal.Copy(new byte[840],0,info,840);
    Marshal.WriteInt32(info,840);
    if(!EnumDisplayDevicesW(IntPtr.Zero,i,info,2))break;
    int f=Marshal.ReadInt32(info,324);
    if((f&1)==0)continue;
    active++;
    Log("Active "+Marshal.PtrToStringUni(new IntPtr(info.ToInt32()+4),32).Split((char)0)[0]+" flags="+H(f)+" bit23="+((f&0x800000)!=0)+" mirror="+((f&8)!=0));
   }
  }finally{Marshal.FreeHGlobal(info);}
  Log("Active count="+active);
  Guid id=new Guid("7B7166EC-21C7-44AE-B21A-C9AE321AE369");
  IntPtr factory;
  status=CreateDXGIFactory(ref id,out factory);
  Log("CreateDXGIFactory="+H(status));
  if(status<0||factory==IntPtr.Zero)return;
  try{
   EnumFn get=(EnumFn)Marshal.GetDelegateForFunctionPointer(Marshal.ReadIntPtr(Marshal.ReadIntPtr(factory),7*IntPtr.Size),typeof(EnumFn));
   IntPtr a;
   status=get(factory,0,out a);
   Log("DXGI adapter 0="+H(status));
   if(status<0||a==IntPtr.Zero)return;
   try{
    foreach(int level in new int[]{0x9300,0x9200,0x9100}){
     if(Try(a,level,0x99))return;
    }
    Try(a,0x9100,0);
   }finally{Marshal.Release(a);}
  }finally{Marshal.Release(factory);}
 }
}

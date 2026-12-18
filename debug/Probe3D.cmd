@echo off
setlocal EnableExtensions DisableDelayedExpansion
set "PROBE_SOURCE=%~f0"
set "PROBE_OUT=%~dp0gma9-probe-%RANDOM%.txt"
> "%PROBE_OUT%" echo gma9 Direct3D probe - %DATE% %TIME%
if errorlevel 1 (
 echo Copy this file to a writable folder and try again.
 pause
 exit /b 1
)
cd /d "%SystemRoot%\System32"
powershell.exe -NoProfile -NonInteractive -Command "$ErrorActionPreference='Stop';try{$src=[IO.File]::ReadAllText($env:PROBE_SOURCE); $src=$src.Substring($src.LastIndexOf('// CSharp start')); Add-Type -TypeDefinition $src -Language CSharp -ErrorAction Stop; [GmaProbe]::Run($env:PROBE_OUT)}catch{[IO.File]::AppendAllText($env:PROBE_OUT,($_ | Out-String));exit 1}"
if errorlevel 1 >> "%PROBE_OUT%" echo Probe stopped before completion.
start "" notepad.exe "%PROBE_OUT%"
exit /b
// CSharp start
using System;
using System.IO;
using System.Text;
using System.Runtime.InteropServices;
using System.Diagnostics;
using Microsoft.Win32;

public static class GmaProbe {
    static string output;
    static void Log(string msg){ File.AppendAllText(output,msg+Environment.NewLine,Encoding.ASCII); }
    static string Hex(int n){return "0x"+n.ToString("X8");}
    [DllImport("d3d9.dll")] static extern IntPtr Direct3DCreate9(uint sdk);
    [DllImport("d3d9.dll")] static extern int Direct3DCreate9Ex(uint sdk,out IntPtr d);
    [DllImport("dwmapi.dll")] static extern int DwmIsCompositionEnabled(out int enabled);
    [DllImport("kernel32.dll",CharSet=CharSet.Unicode)] static extern IntPtr GetModuleHandle(string name);
    [DllImport("kernel32.dll",CharSet=CharSet.Ansi,ExactSpelling=true)] static extern IntPtr GetProcAddress(IntPtr module,string name);
    [DllImport("user32.dll",CharSet=CharSet.Unicode)] static extern IntPtr CreateWindowEx(uint ex,string cls,string title,uint style,int x,int y,int w,int h,IntPtr parent,IntPtr menu,IntPtr inst,IntPtr data);
    [DllImport("user32.dll")] static extern bool DestroyWindow(IntPtr w);
    [StructLayout(LayoutKind.Sequential)] struct Mode {public uint width,height,hz,format;}
    [StructLayout(LayoutKind.Sequential)] struct PP {
        public uint width,height,format,count,multi,quality,swap;
        public IntPtr window;
        public uint windowed,depth,zformat,flags,rate,interval;
    }
    delegate uint ReleaseFn(IntPtr p);
    delegate uint CountFn(IntPtr p);
    delegate int IdFn(IntPtr p,uint i,uint flags,IntPtr id);
    delegate int ModeFn(IntPtr p,uint i,out Mode m);
    delegate int CheckFn(IntPtr p,uint i,uint type,uint display,uint back,int windowed);
    delegate int CapsFn(IntPtr p,uint i,uint type,IntPtr caps);
    delegate int CreateFn(IntPtr p,uint i,uint type,IntPtr win,uint flags,ref PP pp,out IntPtr dev);
    delegate int ExFn(IntPtr p,uint i,uint type,IntPtr win,uint flags,ref PP pp,IntPtr full,out IntPtr dev);
    static Delegate Method(IntPtr p,int index,Type type) {
        IntPtr addr=Marshal.ReadIntPtr(Marshal.ReadIntPtr(p),index*IntPtr.Size);
        return Marshal.GetDelegateForFunctionPointer(addr,type);
    }
    static void Release(IntPtr p){if(p!=IntPtr.Zero)((ReleaseFn)Method(p,2,typeof(ReleaseFn)))(p);}
    static void Modules(){
        IntPtr m=GetModuleHandle("gma9umd.dll");
        Log("gma9umd loaded="+(m!=IntPtr.Zero)+" OpenAdapter="+(m!=IntPtr.Zero && GetProcAddress(m,"OpenAdapter")!=IntPtr.Zero));
    }
    static void Probe(IntPtr d,IntPtr w,bool ex){
        if(d==IntPtr.Zero){Log("No Direct3D object");return;}
        try{
            uint n=((CountFn)Method(d,4,typeof(CountFn)))(d);
            Log("Adapters="+n);
            if(n==0)return;
            IntPtr id=Marshal.AllocHGlobal(2048);
            try{
                int idhr=((IdFn)Method(d,5,typeof(IdFn)))(d,0,0,id);
                Log("GetAdapterIdentifier="+Hex(idhr));
                if(idhr>=0)Log("Driver="+Marshal.PtrToStringAnsi(id,512).Split((char)0)[0]+" Description="+Marshal.PtrToStringAnsi(new IntPtr(id.ToInt32()+512),512).Split((char)0)[0]);
            }finally{Marshal.FreeHGlobal(id);}
            Mode m;
            int hr=((ModeFn)Method(d,8,typeof(ModeFn)))(d,0,out m);
            Log("DisplayMode="+Hex(hr)+" "+m.width+"x"+m.height+" format="+m.format);
            uint fmt=(hr>=0 && m.format!=0)?m.format:22u;
            IntPtr mem=Marshal.AllocHGlobal(512);
            try {
                Log("Calling GetDeviceCaps HAL");
                hr=((CapsFn)Method(d,14,typeof(CapsFn)))(d,0,1,mem);
                Log("GetDeviceCaps="+Hex(hr));
                if(hr>=0)Log("DevCaps="+Hex(Marshal.ReadInt32(mem,28))+" VS="+Hex(Marshal.ReadInt32(mem,196))+" PS="+Hex(Marshal.ReadInt32(mem,204)));
            }finally{Marshal.FreeHGlobal(mem);}
            Modules();
            foreach(uint back in new uint[]{fmt,21u}){
                hr=((CheckFn)Method(d,9,typeof(CheckFn)))(d,0,1,fmt,back,1);
                Log("CheckDeviceType HAL format="+back+" hr="+Hex(hr));
            }
            foreach(uint flags in new uint[]{64u,32u}){
                PP pp=new PP();
                pp.width=64;pp.height=64;pp.format=fmt;pp.count=1;pp.swap=1;pp.window=w;pp.windowed=1;
                IntPtr dev=IntPtr.Zero;
                Log("Calling "+(ex?"CreateDeviceEx":"CreateDevice")+" HAL "+(flags==64?"HWVP":"SWVP"));
                if(ex)hr=((ExFn)Method(d,20,typeof(ExFn)))(d,0,1,w,flags,ref pp,IntPtr.Zero,out dev);
                else hr=((CreateFn)Method(d,16,typeof(CreateFn)))(d,0,1,w,flags,ref pp,out dev);
                Log("Result="+Hex(hr)+" device="+(dev!=IntPtr.Zero));
                Modules();
                if(hr>=0 && dev!=IntPtr.Zero){Release(dev);break;}
            }
        }finally{Release(d);}
    }
    public static void Run(string path){
        output=path;
        Log("OS="+Environment.OSVersion.Version+" bits="+IntPtr.Size*8);
        if(IntPtr.Size!=4 || Marshal.SizeOf(typeof(PP))!=56){Log("Requires 32-bit process");return;}
        foreach(string f in new string[]{"d3d9.dll","gma9umd.dll",@"drivers\gma9kmd.sys"}){
            string p=Path.Combine(Environment.SystemDirectory,f);
            Log(f+" "+(File.Exists(p)?FileVersionInfo.GetVersionInfo(p).FileVersion+" bytes="+new FileInfo(p).Length:"MISSING"));
        }
        foreach(string key in new string[]{@"HKEY_LOCAL_MACHINE\SOFTWARE\Microsoft\Direct3D\Drivers",@"HKEY_CURRENT_USER\Software\Microsoft\Direct3D\Drivers"})
            Log(key+" SoftwareOnly="+Registry.GetValue(key,"SoftwareOnly","unset"));
        int enabled;
        int hr=DwmIsCompositionEnabled(out enabled);
        Log("Composition="+enabled+" hr="+Hex(hr));
        IntPtr w=CreateWindowEx(0,"STATIC","gma9",0x80000000u,0,0,64,64,IntPtr.Zero,IntPtr.Zero,GetModuleHandle(null),IntPtr.Zero);
        if(w==IntPtr.Zero){Log("Window creation failed");return;}
        try{
            Log("Direct3DCreate9");
            Probe(Direct3DCreate9(32),w,false);
            Log("Direct3DCreate9Ex");
            IntPtr d;
            hr=Direct3DCreate9Ex(32,out d);
            Log("Direct3DCreate9Ex="+Hex(hr));
            if(hr>=0)Probe(d,w,true);
        }finally{DestroyWindow(w);}
        Log("Probe complete");
    }
}

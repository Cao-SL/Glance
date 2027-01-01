// One test instance of Glance: started on a desktop of its own, driven with the remote commands (see the main README.md).
// The desktop keeps the windows off the screen and gives each instance its own foreground window and focus, so
// instances side by side (and the person at the keyboard) do not disturb each other. The job ends the instance and
// whatever it started, also when the runner itself is ended.
using System;
using System.Collections;
using System.Collections.Generic;
using System.ComponentModel;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;

namespace Regress {
public sealed class App : IDisposable {
  [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)] struct STARTUPINFO {
    public int cb; public string r1, desktop, title; public int x, y, w, h, cx, cy, fill, flags; public short show, cb2;
    public IntPtr r2, i, o, e;
  }
  [StructLayout(LayoutKind.Sequential)] struct PROCESS_INFORMATION { public IntPtr process, thread; public int pid, tid; }
  [StructLayout(LayoutKind.Sequential)] struct COPYDATA { public IntPtr what; public int size; public IntPtr data; }
  [StructLayout(LayoutKind.Sequential)] struct JOBLIMIT {
    public long t1, t2; public uint flags; public UIntPtr min, max; public uint count; public UIntPtr affinity;
    public uint prio, sched; public ulong a, b, c, d, e, f; public UIntPtr m1, m2, m3, m4;
  }
  delegate bool EnumProc(IntPtr h, IntPtr l);
  [DllImport("kernel32", CharSet = CharSet.Unicode, SetLastError = true)] static extern bool CreateProcessW(string exe,
      StringBuilder cmd, IntPtr a, IntPtr b, bool inherit, uint flags, IntPtr env, string cwd, ref STARTUPINFO si, out PROCESS_INFORMATION pi);
  [DllImport("kernel32", CharSet = CharSet.Unicode, SetLastError = true)] static extern IntPtr CreateJobObjectW(IntPtr a, string name);
  [DllImport("kernel32", SetLastError = true)] static extern bool SetInformationJobObject(IntPtr j, int c, ref JOBLIMIT l, int n);
  [DllImport("kernel32", SetLastError = true)] static extern bool AssignProcessToJobObject(IntPtr j, IntPtr p);
  [DllImport("kernel32")] static extern bool TerminateJobObject(IntPtr j, uint code);
  [DllImport("kernel32")] static extern uint ResumeThread(IntPtr t);
  [DllImport("kernel32")] static extern bool CloseHandle(IntPtr h);
  [DllImport("kernel32")] static extern uint WaitForSingleObject(IntPtr h, uint ms);
  [DllImport("kernel32")] static extern bool GetExitCodeProcess(IntPtr h, out int code);
  [DllImport("user32", CharSet = CharSet.Unicode, SetLastError = true)] static extern IntPtr CreateDesktopW(string name, IntPtr d,
      IntPtr m, uint flags, uint access, IntPtr a);
  [DllImport("user32", SetLastError = true)] static extern bool SetThreadDesktop(IntPtr d);
  [DllImport("user32")] static extern bool CloseDesktop(IntPtr d);
  [DllImport("user32")] static extern bool EnumWindows(EnumProc p, IntPtr l);
  [DllImport("user32")] static extern bool EnumChildWindows(IntPtr h, EnumProc p, IntPtr l);
  [DllImport("user32")] static extern uint GetWindowThreadProcessId(IntPtr h, out int pid);
  [DllImport("user32")] static extern bool IsWindowVisible(IntPtr h);
  [DllImport("user32", CharSet = CharSet.Unicode)] static extern int GetClassNameW(IntPtr h, StringBuilder s, int n);
  [DllImport("user32", CharSet = CharSet.Unicode)] static extern IntPtr SendMessageTimeoutW(IntPtr h, uint m, IntPtr w, ref COPYDATA l, uint f, uint t, out IntPtr r);
  [DllImport("user32", CharSet = CharSet.Unicode)] static extern IntPtr SendMessageTimeoutW(IntPtr h, uint m, IntPtr w, StringBuilder l, uint f, uint t, out IntPtr r);
  [DllImport("user32", CharSet = CharSet.Unicode)] static extern IntPtr SendMessageTimeoutW(IntPtr h, uint m, IntPtr w, string l, uint f, uint t, out IntPtr r);
  [DllImport("user32")] static extern bool PostMessageW(IntPtr h, uint m, IntPtr w, IntPtr l);
  [DllImport("user32")] static extern IntPtr GetDlgItem(IntPtr h, int id);
  [DllImport("user32")] static extern IntPtr MB_GetString(uint i);  // what Windows writes on button i of a message box

  [DllImport("kernel32", SetLastError = true)] static extern IntPtr OpenProcess(uint access, bool inherit, int pid);
  [DllImport("kernel32", CharSet = CharSet.Unicode)] static extern bool QueryFullProcessImageNameW(IntPtr p, uint flags, StringBuilder s, ref int n);

  readonly string reply_, exe_;
  IntPtr desk_, job_, process_, window_;
  int replies_;
  public int Pid { get; private set; }
  public bool Running => process_ != IntPtr.Zero && WaitForSingleObject(process_, 0) != 0;
  public int ExitCode { get { int c = -1; if (process_ != IntPtr.Zero) GetExitCodeProcess(process_, out c); return c; } }

  // replies: a path the answers are written to (a number is appended); visible: on the user's own desktop, to look at
  public App(string exe, string args, string cwd, IDictionary env, string replies, bool visible) {
    reply_ = replies;
    exe_ = exe;
    var si = new STARTUPINFO { cb = Marshal.SizeOf<STARTUPINFO>(), flags = 1, show = 4 };  // SW_SHOWNOACTIVATE
    if (!visible) {
      string name = "glance-regress-" + Guid.NewGuid().ToString("N");
      desk_ = CreateDesktopW(name, IntPtr.Zero, IntPtr.Zero, 0, 0x10000000, IntPtr.Zero);
      if (desk_ == IntPtr.Zero) throw new Win32Exception();
      si.desktop = "WinSta0\\" + name;
    }
    var all = new SortedDictionary<string, string>(StringComparer.OrdinalIgnoreCase);
    foreach (DictionaryEntry e in Environment.GetEnvironmentVariables()) all[(string)e.Key] = (string)e.Value;
    foreach (DictionaryEntry e in env) if (e.Value == null) all.Remove((string)e.Key); else all[(string)e.Key] = e.Value.ToString();
    var block = new StringBuilder();
    foreach (var e in all) block.Append(e.Key).Append('=').Append(e.Value).Append('\0');
    IntPtr mem = Marshal.StringToHGlobalUni(block.Append('\0').ToString());
    job_ = CreateJobObjectW(IntPtr.Zero, null);
    var limit = new JOBLIMIT { flags = 0x2000 };  // KILL_ON_JOB_CLOSE
    SetInformationJobObject(job_, 9, ref limit, Marshal.SizeOf<JOBLIMIT>());
    PROCESS_INFORMATION pi;
    bool ok = CreateProcessW(exe, new StringBuilder("\"" + exe + "\" " + args), IntPtr.Zero, IntPtr.Zero, false, 0x404, mem, cwd, ref si, out pi);
    int err = Marshal.GetLastWin32Error();
    Marshal.FreeHGlobal(mem);
    if (!ok) throw new Win32Exception(err);
    AssignProcessToJobObject(job_, pi.process);
    ResumeThread(pi.thread);
    CloseHandle(pi.thread);
    process_ = pi.process;
    Pid = pi.pid;
  }

  // window messages reach a desktop only from a thread that is on it
  T On<T>(Func<T> f) {
    T r = default; Exception x = null;
    var t = new Thread(() => {
      try { if (desk_ != IntPtr.Zero && !SetThreadDesktop(desk_)) throw new Win32Exception(); r = f(); } catch (Exception e) { x = e; }
    });
    t.Start(); t.Join();
    if (x != null) throw x;
    return r;
  }
  static string Class(IntPtr h) { var s = new StringBuilder(64); GetClassNameW(h, s, 64); return s.ToString(); }
  static string Text(IntPtr h) { var s = new StringBuilder(4096); SendMessageTimeoutW(h, 0xD, (IntPtr)4096, s, 2, 2000, out _); return s.ToString(); }
  IntPtr FindTop(Func<IntPtr, string, bool> pred) {
    IntPtr found = IntPtr.Zero;
    EnumWindows((h, l) => {
      GetWindowThreadProcessId(h, out int p);
      if (p != Pid || !pred(h, Class(h))) return true;
      found = h;
      return false;
    }, IntPtr.Zero);
    return found;
  }
  static bool IsDialog(IntPtr h, string c) => IsWindowVisible(h) && (c == "#32770" || c.StartsWith("GlancePrompt"));

  public bool WaitWindow(int ms) {
    for (long end = Environment.TickCount64 + ms; Environment.TickCount64 < end && Running; Thread.Sleep(20)) {
      window_ = On(() => FindTop((h, c) => c == "GlanceMain" && IsWindowVisible(h)));
      if (window_ != IntPtr.Zero) return true;
    }
    return false;
  }

  // the processes that show a window of this exe (an update starts another one, "new window" a second one)
  public int[] Others() => On(() => {
    var pids = new List<int>();
    EnumWindows((h, l) => {
      if (Class(h) != "GlanceMain") return true;
      GetWindowThreadProcessId(h, out int p);
      if (p != Pid && !pids.Contains(p) && ExeOf(p).Equals(exe_, StringComparison.OrdinalIgnoreCase)) pids.Add(p);
      return true;
    }, IntPtr.Zero);
    return pids.ToArray();
  });
  static string ExeOf(int pid) {
    IntPtr p = OpenProcess(0x1000, false, pid);
    if (p == IntPtr.Zero) return "";
    var s = new StringBuilder(1024); int n = s.Capacity;
    bool ok = QueryFullProcessImageNameW(p, 0, s, ref n);
    CloseHandle(p);
    return ok ? s.ToString() : "";
  }
  // from now on commands go to that one (it is in the same job)
  public bool Follow(int pid, int ms) {
    IntPtr p = OpenProcess(0x101000, false, pid);  // SYNCHRONIZE, PROCESS_QUERY_LIMITED_INFORMATION
    if (p == IntPtr.Zero) return false;
    CloseHandle(process_);
    process_ = p; Pid = pid;
    return WaitWindow(ms);
  }

  string SendNow(string cmd, int ms) {
    string file = reply_ + Interlocked.Increment(ref replies_), payload = file + "\n" + cmd;
    var cd = new COPYDATA { what = (IntPtr)2, size = payload.Length * 2, data = Marshal.StringToHGlobalUni(payload) };
    IntPtr ok = SendMessageTimeoutW(window_, 0x4A, IntPtr.Zero, ref cd, 0, (uint)ms, out _);
    Marshal.FreeHGlobal(cd.data);
    if (ok == IntPtr.Zero) return Running ? "error: no response" : "error: Glance has ended, exit code " + ExitCode;
    if (!File.Exists(file)) return "";
    string s = File.ReadAllText(file, Encoding.UTF8);
    File.Delete(file);
    return s.TrimEnd();
  }
  public string Send(string cmd, int ms) => On(() => SendNow(cmd, ms));

  // the dialog that is up, as text ("" if none)
  public string Dialog() => On(() => Describe(FindTop(IsDialog)));
  // OK, Cancel, Yes and No are written in the language of Windows: always the same here
  static readonly (uint, string)[] buttons_ = { (0, "\u786E\u5B9A"), (1, "\u53D6\u6D88"), (5, "\u662F(&Y)"), (6, "\u5426(&N)") };
  static string Label(string text) {
    foreach (var (i, name) in buttons_) if (text == Marshal.PtrToStringUni(MB_GetString(i))) return name;
    return text;
  }
  static string Describe(IntPtr d) {
    if (d == IntPtr.Zero) return "";
    var s = new StringBuilder("[" + Text(d) + "]");
    EnumChildWindows(d, (h, l) => { var t = Text(h); var c = Class(h); if (t.Length > 0) s.Append('\n').Append(c).Append(": ").Append(c == "Button" ? Label(t) : t); return true; }, IntPtr.Zero);
    return s.ToString();
  }
  // presses a button of the dialog (1 OK, 2 Cancel, 6 Yes, 7 No), after filling in its edit box
  public bool Press(int id, string text) => On(() => {
    IntPtr d = FindTop(IsDialog);
    if (d == IntPtr.Zero) return false;
    if (!string.IsNullOrEmpty(text)) SendMessageTimeoutW(GetDlgItem(d, 100), 0xC, IntPtr.Zero, text, 2, 2000, out _);
    return PostMessageW(d, 0x111, (IntPtr)id, IntPtr.Zero);
  });

  // a command that asks something: { reply, what the dialog said }; the dialog may also come up after the reply
  public string[] Ask(string cmd, int button, string text, int ms) {
    string reply = null, said = "";
    var t = new Thread(() => { try { reply = Send(cmd, ms); } catch (Exception e) { reply = "error: " + e.Message; } });
    t.Start();
    for (long end = Environment.TickCount64 + ms; said == "" && Environment.TickCount64 < end && Running; Thread.Sleep(20)) said = Dialog();
    if (said != "") {
      Press(button, text);
      for (long end = Environment.TickCount64 + 5000; Dialog() == said && Environment.TickCount64 < end; Thread.Sleep(20)) {}
    }
    t.Join();
    return new[] { reply, said };
  }

  // what Windows says when it shuts down or restarts
  public bool EndSession() => On(() => SendMessageTimeoutW(window_, 0x11, IntPtr.Zero, (string)null, 0, 20000, out IntPtr r) != IntPtr.Zero && r != IntPtr.Zero);

  public bool WaitExit(int ms) => WaitForSingleObject(process_, (uint)ms) == 0;
  public void Dispose() {
    if (job_ != IntPtr.Zero) { TerminateJobObject(job_, 1); if (process_ != IntPtr.Zero) WaitForSingleObject(process_, 5000); CloseHandle(job_); }
    if (process_ != IntPtr.Zero) CloseHandle(process_);
    if (desk_ != IntPtr.Zero) CloseDesktop(desk_);
    job_ = process_ = desk_ = IntPtr.Zero;
  }
}
}

//go:build windows

package winbridge

import (
 "encoding/binary"
 "encoding/json"
 "errors"
 "fmt"
 "os"
 "path/filepath"
 "runtime"
 "strings"
 "syscall"
 "time"
 "unicode/utf16"
 "unsafe"
)

var (
 user=syscall.NewLazyDLL("user32.dll")
 kernel=syscall.NewLazyDLL("kernel32.dll")
 gdi=syscall.NewLazyDLL("gdi32.dll")
 shell=syscall.NewLazyDLL("shell32.dll")
 psapi=syscall.NewLazyDLL("psapi.dll")
 winmm=syscall.NewLazyDLL("winmm.dll")
)

type System struct{}
func NewSystem()(*System,error){
 if unsafe.Sizeof(uintptr(0))!=8{return nil,errors.New("only Windows amd64/arm64 is supported")}
 p:=user.NewProc("SetProcessDpiAwarenessContext");if p.Find()==nil{p.Call(^uintptr(3))}
 return &System{},nil
}
func call(d *syscall.LazyDLL,name string,args ...any)(uintptr,error){
 p:=d.NewProc(name);if e:=p.Find();e!=nil{return 0,e}
 values:=make([]uintptr,len(args))
 var pins runtime.Pinner
 defer pins.Unpin()
 for i,a:=range args{switch v:=a.(type){
  case uintptr:values[i]=v
  case int:values[i]=uintptr(v)
  case uint32:values[i]=uintptr(v)
  case unsafe.Pointer:if v!=nil{pins.Pin(v)};values[i]=uintptr(v)
  default:return 0,fmt.Errorf("unsupported native argument %T",a)
 }}
 r,_,e:=p.Call(values...)
 runtime.KeepAlive(args)
 return r,e
}
func get(d *syscall.LazyDLL,name string,args ...any)uintptr{r,_:=call(d,name,args...);return r}
func checked(d *syscall.LazyDLL,name string,args ...any)(uintptr,error){
 r,e:=call(d,name,args...);if r==0{return 0,fmt.Errorf("%s failed: %v",name,e)};return r,nil
}
func ptr[T any](p *T)unsafe.Pointer{return unsafe.Pointer(p)}
func wide(s string)([]uint16,error){return syscall.UTF16FromString(s)}
func waitFor(d time.Duration,p func()bool)bool{
 end:=time.Now().Add(d);for {if p(){return true};if time.Now().After(end){return false};time.Sleep(40*time.Millisecond)}
}
type point struct{X,Y int32}
type rect struct{L,T,R,B int32}
type winInfo struct{
 HWND uintptr `json:"hwnd"`
 PID uint32 `json:"pid"`
 Title string `json:"title"`
 Class string `json:"class_name"`
 Rect [4]int32 `json:"rect"`
}
func pid(h uintptr)uint32{var p uint32;get(user,"GetWindowThreadProcessId",h,ptr(&p));return p}
func target(a Args)(uintptr,error){
 h,e:=a.Handle("hwnd",false);if e!=nil{return 0,e};if get(user,"IsWindow",h)==0{return 0,errors.New("window not present")}
 if _,ok:=a["pid"];ok{p,e:=a.Int("pid",1,4294967295,false,0);if e!=nil||pid(h)!=uint32(p){return 0,errors.New("window identity changed")}}
 return h,nil
}
func rootWindow(h uintptr)uintptr{return get(user,"GetAncestor",h,2)}
func foreground(h uintptr)bool{return get(user,"GetForegroundWindow")==rootWindow(h)}
func position()(point,error){
 var p point;_,e:=checked(user,"GetCursorPos",ptr(&p));return p,e
}
func packed(p point)uintptr{return uintptr(uint64(uint32(p.X))|uint64(uint32(p.Y))<<32)}
func hit(p point)uintptr{return get(user,"WindowFromPoint",packed(p))}
func inside(h,child uintptr)bool{return child!=0&&(child==h||get(user,"IsChild",h,child)!=0)}
func info(h uintptr)(winInfo,error){
 var row winInfo;row.HWND=h;row.PID=pid(h);if row.PID==0{return row,errors.New("window disappeared")}
 t:=make([]uint16,1024);c:=make([]uint16,256);var r rect
 get(user,"GetWindowTextW",h,ptr(&t[0]),uintptr(len(t)))
 get(user,"GetClassNameW",h,ptr(&c[0]),uintptr(len(c)))
 if _,e:=checked(user,"GetWindowRect",h,ptr(&r));e!=nil{return row,e}
 row.Title=syscall.UTF16ToString(t);row.Class=syscall.UTF16ToString(c);row.Rect=[4]int32{r.L,r.T,r.R,r.B};return row,nil
}
// Callback is stable: syscall.NewCallback must not be allocated on every poll.
type enumContext struct{handles []uintptr}
var enumCallback=syscall.NewCallback(func(h,context uintptr)uintptr{
 c:=(*enumContext)(unsafe.Pointer(context))
 if len(c.handles)>=512{return 0}
 if get(user,"IsWindowVisible",h)!=0{c.handles=append(c.handles,h)}
 return 1
})
func windows(parent uintptr)[]winInfo{
 c:=enumContext{handles:make([]uintptr,0,64)}
 if parent==0{get(user,"EnumWindows",enumCallback,ptr(&c))}else{get(user,"EnumChildWindows",parent,enumCallback,ptr(&c))}
 runtime.KeepAlive(&c)
 rows:=make([]winInfo,0,len(c.handles));for _,h:=range c.handles{if row,e:=info(h);e==nil{rows=append(rows,row)}};return rows
}

type counters struct{CB,Faults uint32;Peak,Working,PagedPeak,Paged,NonPagedPeak,NonPaged,Pagefile,PagefilePeak uintptr}
func (*System) Memory()*uint64{
 c:=counters{CB:uint32(unsafe.Sizeof(counters{}))}
 if get(psapi,"GetProcessMemoryInfo",get(kernel,"GetCurrentProcess"),ptr(&c),uintptr(c.CB))==0{return nil}
 v:=uint64(c.Working);return &v
}

// A named Windows mutex serializes desktop work across the independent .exe
// processes in the same interactive session. Release on the owning OS thread.
func (*System) Lock(q Request)(func(),error){
 if q.Tool=="filesystem"||q.Tool=="ipc"||q.Tool=="audio"{return func(){},nil}
 name,_:=wide("Local\\ZTI-Windows-Desktop-Operation-v1")
 runtime.LockOSThread()
 h,e:=checked(kernel,"CreateMutexW",0,0,ptr(&name[0]))
 runtime.KeepAlive(name)
 if e!=nil{runtime.UnlockOSThread();return nil,e}
 w:=get(kernel,"WaitForSingleObject",h,15000)
 if w!=0&&w!=0x80{get(kernel,"CloseHandle",h);runtime.UnlockOSThread();return nil,errors.New("desktop mutex wait failed or timed out")}
 return func(){get(kernel,"ReleaseMutex",h);get(kernel,"CloseHandle",h);runtime.UnlockOSThread()},nil
}
func (*System) Capture(q Request,a Args,root string)(map[string]any,error){
 z:=map[string]any{"pid":os.Getpid()}
 if q.Tool=="mouse"||q.Tool=="keyboard"||q.Tool=="window_focus"||q.Tool=="process"||q.Tool=="window_detect"{
  z["foreground"]=get(user,"GetForegroundWindow")
  if _,ok:=a["hwnd"];ok{
   var h uintptr;var e error;if q.Tool=="window_detect"{h,e=a.Handle("hwnd",false);if e==nil&&get(user,"IsWindow",h)==0{e=errors.New("parent window missing")}}else{h,e=target(a)};if e!=nil{return nil,e};p:=pid(h);z["hwnd"]=h;z["window_pid"]=p
   if q.Tool!="window_detect"{a["pid"]=[]byte(fmt.Sprint(p))}
  }
 }
 if q.Tool=="mouse"{p,e:=position();if e!=nil{return nil,e};z["cursor"]=p}
 if q.Tool=="clipboard"{z["sequence"]=get(user,"GetClipboardSequenceNumber")}
 if q.Tool=="screen"{z["geometry"]=geometry()}
 if q.Tool=="filesystem"||q.Tool=="screen"||q.Tool=="audio"{
  s,e:=a.Text("path",4096,true);if e!=nil{return nil,e}
  if s!=""{p,e:=Workspace(root,s);if e!=nil{return nil,e};st,e:=os.Stat(p);z["file_exists"]=e==nil;if e==nil{z["file_bytes"]=st.Size()}}
 }
 return z,nil
}
func (*System) Execute(q Request,a Args,root string)(map[string]any,bool,error){
 switch q.Tool{
 case "ipc":return map[string]any{"pid":os.Getpid(),"protocol":"json-stdio-v1"},true,nil
 case "filesystem":return fileOperation(q,a,root)
 case "window_detect":
  h,e:=a.Handle("hwnd",true);if e!=nil{return nil,false,e};rows:=windows(h)
  if q.Action=="find"{
   title,e:=a.Text("title",1024,true);if e!=nil{return nil,false,e};class,e:=a.Text("class_name",256,true);if e!=nil{return nil,false,e};p,e:=a.Int("pid",1,4294967295,true,0);if e!=nil{return nil,false,e}
   if title==""&&class==""&&p==0{return nil,false,errors.New("window selector required")}
   matches:=[]winInfo{};for _,r:=range rows{if (title==""||strings.Contains(strings.ToLower(r.Title),strings.ToLower(title)))&&(class==""||strings.EqualFold(r.Class,class))&&(p==0||r.PID==uint32(p)){matches=append(matches,r)}};rows=matches
  };return map[string]any{"matches":rows,"count":len(rows)},true,nil
 case "window_focus":
  h,e:=target(a);if e!=nil{return nil,false,e};p:=pid(h);if get(user,"IsIconic",h)!=0{get(user,"ShowWindow",h,9)}
  accepted:=get(user,"SetForegroundWindow",h)!=0
  ok:=waitFor(2*time.Second,func()bool{return get(user,"GetForegroundWindow")==h&&pid(h)==p})
  return map[string]any{"hwnd":h,"pid":p,"api_accepted":accepted,"foreground":get(user,"GetForegroundWindow")},ok,nil
 case "mouse":return mouse(q,a)
 case "keyboard":return keyboard(q,a)
 case "process":return process(q,a)
 case "screen":return screen(a,root)
 case "clipboard":return clipboard(q,a)
 case "audio":return audio(a,root)
 }
 return nil,false,errors.New("unknown native tool")
}

// INPUT has size 40 on the supported 64-bit Windows ABI. Use explicit union
// storage to prevent Go struct field padding from changing native layout.
type input struct{Kind,Pad uint32;Union [32]byte}
func mouseInput(flag uint32)input{var i input;binary.LittleEndian.PutUint32(i.Union[12:16],flag);return i}
func keyInput(vk,scan uint16,flag uint32)input{
 i:=input{Kind:1};binary.LittleEndian.PutUint16(i.Union[0:2],vk);binary.LittleEndian.PutUint16(i.Union[2:4],scan);binary.LittleEndian.PutUint32(i.Union[4:8],flag);return i
}
func send(items []input)(int,error){
 if len(items)==0{return 0,errors.New("empty input")}
 n,e:=call(user,"SendInput",uintptr(len(items)),ptr(&items[0]),unsafe.Sizeof(items[0]));runtime.KeepAlive(items)
 if n!=uintptr(len(items)){return int(n),fmt.Errorf("SendInput inserted %d/%d; partial effects possible: %v",n,len(items),e)};return int(n),nil
}
type expectation struct{H uintptr;PID uint32;Text string}
func observe(h uintptr)(string,error){
 b:=make([]uint16,4096);var out uintptr
 _,e:=checked(user,"SendMessageTimeoutW",h,0x000D,uintptr(len(b)),ptr(&b[0]),2,500,ptr(&out))
 runtime.KeepAlive(b);if e!=nil{return "",e};return syscall.UTF16ToString(b),nil
}
func expect(a Args,h uintptr)(*expectation,error){
 raw,ok:=a["expect"];if !ok{return nil,nil};var ex Args
 if e:=json.Unmarshal(raw,&ex);e!=nil||len(ex)!=2{return nil,errors.New("expect requires hwnd and text")}
 target,e:=ex.Handle("hwnd",false);if e!=nil{return nil,e};if pid(target)==0||pid(target)!=pid(h){return nil,errors.New("expect target not in authorized process")}
 s,e:=ex.Text("text",4095,false);if e!=nil{return nil,e};before,e:=observe(target);if e!=nil{return nil,e};if before==s{return nil,errors.New("expected text already present")}
 return &expectation{target,pid(target),s},nil
}
func readback(ex *expectation)bool{
 if ex==nil{return false}
 return waitFor(2*time.Second,func()bool{if pid(ex.H)!=ex.PID{return false};v,e:=observe(ex.H);return e==nil&&v==ex.Text})
}
func geometry()[4]int32{return [4]int32{int32(get(user,"GetSystemMetrics",76)),int32(get(user,"GetSystemMetrics",77)),int32(get(user,"GetSystemMetrics",78)),int32(get(user,"GetSystemMetrics",79))}}
func mouse(q Request,a Args)(map[string]any,bool,error){
 x,e:=a.Int("x",-32768,32767,false,0);if e!=nil{return nil,false,e};y,e:=a.Int("y",-32768,32767,false,0);if e!=nil{return nil,false,e}
 g:=geometry();if x<int64(g[0])||x>=int64(g[0])+int64(g[2])||y<int64(g[1])||y>=int64(g[1])+int64(g[3]){return nil,false,errors.New("outside virtual desktop")}
 p:=point{int32(x),int32(y)};var h uintptr;var ex *expectation;var down,up uint32
 if q.Action=="click"{
  h,e=target(a);if e!=nil{return nil,false,e};if !inside(h,hit(p))||!foreground(h){return nil,false,errors.New("target point or foreground mismatch")}
  button,e:=a.Text("button",8,true);if e!=nil{return nil,false,e};switch button{case "", "left":down,up=2,4;case "right":down,up=8,16;default:return nil,false,errors.New("invalid button")}
  ex,e=expect(a,h);if e!=nil{return nil,false,e}
 }
 if _,e=checked(user,"SetCursorPos",uintptr(x),uintptr(y));e!=nil{return nil,false,e};pos,e:=position();if e!=nil{return nil,false,e}
 if q.Action=="move"{return map[string]any{"x":pos.X,"y":pos.Y,"hit_hwnd":hit(pos)},pos==p,nil}
 if actual,e:=target(a);e!=nil||actual!=h||pos!=p||!inside(h,hit(pos))||!foreground(h){return nil,false,errors.New("target changed before click")}
 n,e:=send([]input{mouseInput(down),mouseInput(up)});if e!=nil{return map[string]any{"inserted":n},false,e}
 return map[string]any{"inserted":n,"hit_hwnd":hit(pos)},readback(ex),nil
}
func keyboard(q Request,a Args)(map[string]any,bool,error){
 h,e:=target(a);if e!=nil{return nil,false,e};if !foreground(h){return nil,false,errors.New("target not foreground")}
 ex,e:=expect(a,h);if e!=nil{return nil,false,e}
 var items []input
 if q.Action=="type"{s,e:=a.Text("text",4096,false);if e!=nil{return nil,false,e};for _,u:=range utf16.Encode([]rune(s)){items=append(items,keyInput(0,u,4),keyInput(0,u,6))}}else{v,e:=a.Int("vk",1,254,false,0);if e!=nil{return nil,false,e};items=[]input{keyInput(uint16(v),0,0),keyInput(uint16(v),0,2)}}
 if actual,e:=target(a);e!=nil||actual!=h||!foreground(h){return nil,false,errors.New("target changed before input")}
 n,e:=send(items);if e!=nil{return map[string]any{"inserted":n},false,e};return map[string]any{"inserted":n},readback(ex),nil
}

type shellInfo struct{
 Size,Mask uint32
 Hwnd,Verb,File,Parameters,Directory uintptr
 Show int32
 Instance,IDList,Class,ClassKey uintptr
 Hotkey uint32
 Icon,Process uintptr
}
func process(q Request,a Args)(map[string]any,bool,error){
 if q.Action=="close"{
  h,e:=target(a);if e!=nil{return nil,false,e};p:=pid(h)
  if _,e=checked(user,"PostMessageW",h,0x10,0,0);e!=nil{return nil,false,e}
  closed:=waitFor(5*time.Second,func()bool{return get(user,"IsWindow",h)==0||pid(h)!=p})
  return map[string]any{"hwnd":h,"pid":p,"window_closed":closed},closed,nil
 }
 s,e:=a.Text("path",4096,false);if e!=nil{return nil,false,e}
 if s=="notepad.exe"{s=filepath.Join(os.Getenv("SystemRoot"),"System32","notepad.exe")}
 if !filepath.IsAbs(s)||strings.HasPrefix(s,"\\"){return nil,false,errors.New("absolute existing local drive path required")};if _,e=os.Stat(s);e!=nil{return nil,false,e}
 old:=map[uintptr]bool{};for _,r:=range windows(0){old[r.HWND]=true}
 f,e:=wide(s);if e!=nil{return nil,false,e};v,_:=wide("open");var pins runtime.Pinner; pins.Pin(&v[0]);pins.Pin(&f[0]);defer pins.Unpin();i:=shellInfo{Size:uint32(unsafe.Sizeof(shellInfo{})),Mask:0x440,Verb:uintptr(ptr(&v[0])),File:uintptr(ptr(&f[0])),Show:1}
 _,e=checked(shell,"ShellExecuteExW",ptr(&i));runtime.KeepAlive(f);runtime.KeepAlive(v);if e!=nil{return nil,false,e}
 var p uintptr;alive:=false;if i.Process!=0{p=get(kernel,"GetProcessId",i.Process);alive=get(kernel,"WaitForSingleObject",i.Process,0)==258;get(kernel,"CloseHandle",i.Process)}
 var rows []winInfo;if p!=0{waitFor(2*time.Second,func()bool{rows=nil;for _,r:=range windows(0){if uintptr(r.PID)==p&&!old[r.HWND]{rows=append(rows,r)}};return len(rows)==1})}
 out:=map[string]any{"pid":p,"launch_accepted":true,"process_running":alive};if len(rows)==1{out["observed_window"]=rows[0]};return out,len(rows)==1,nil
}

func screen(a Args,root string)(map[string]any,bool,error){
 g:=geometry();w,h:=int(g[2]),int(g[3]);if w<=0||h<=0||int64(w)*int64(h)>16000000{return nil,false,errors.New("unsupported screen geometry")}
 name,e:=a.Text("path",4096,true);if e!=nil{return nil,false,e};if name==""{id,e:=newID();if e!=nil{return nil,false,e};name="screen-"+id+".bmp"};if !strings.EqualFold(filepath.Ext(name),".bmp"){return nil,false,errors.New("bmp required")}
 p,e:=Workspace(root,name);if e!=nil{return nil,false,e}
 dc,e:=checked(user,"GetDC",0);if e!=nil{return nil,false,e};defer get(user,"ReleaseDC",0,dc)
 mem,e:=checked(gdi,"CreateCompatibleDC",dc);if e!=nil{return nil,false,e};defer get(gdi,"DeleteDC",mem)
 bitmap,e:=checked(gdi,"CreateCompatibleBitmap",dc,uintptr(w),uintptr(h));if e!=nil{return nil,false,e};defer get(gdi,"DeleteObject",bitmap)
 old,e:=checked(gdi,"SelectObject",mem,bitmap);if e!=nil||old==^uintptr(0){return nil,false,errors.New("SelectObject failed")}
 _,e=checked(gdi,"BitBlt",mem,0,0,uintptr(w),uintptr(h),dc,uintptr(g[0]),uintptr(g[1]),0x40CC0020)
 get(gdi,"SelectObject",mem,old);if e!=nil{return nil,false,e}
 bmi:=make([]byte,40+1024);binary.LittleEndian.PutUint32(bmi,40);binary.LittleEndian.PutUint32(bmi[4:],uint32(w));binary.LittleEndian.PutUint32(bmi[8:],uint32(-h));binary.LittleEndian.PutUint16(bmi[12:],1);binary.LittleEndian.PutUint16(bmi[14:],32)
 pixels:=make([]byte,w*h*4);lines,_:=call(gdi,"GetDIBits",dc,bitmap,0,uintptr(h),ptr(&pixels[0]),ptr(&bmi[0]),0);runtime.KeepAlive(bmi);runtime.KeepAlive(pixels);if int(lines)!=h{return nil,false,errors.New("GetDIBits incomplete")}
 data:=make([]byte,54+len(pixels));copy(data,"BM");binary.LittleEndian.PutUint32(data[2:],uint32(len(data)));binary.LittleEndian.PutUint32(data[10:],54);copy(data[14:],bmi[:40]);copy(data[54:],pixels)
 hash,e:=writeNew(p,data);return map[string]any{"path":p,"sha256":hash,"geometry":g,"bytes":len(data)},e==nil,e
}

func clipboard(q Request,a Args)(map[string]any,bool,error){
 var owner uintptr;var s string
 if q.Action=="write"{
  var e error;s,e=a.Text("text",32768,false);if e!=nil{return nil,false,e}
  class,_:=wide("STATIC");empty,_:=wide("");owner,e=checked(user,"CreateWindowExW",0,ptr(&class[0]),ptr(&empty[0]),0,0,0,0,0,0,0,get(kernel,"GetModuleHandleW",0),0)
  runtime.KeepAlive(class);runtime.KeepAlive(empty);if e!=nil{return nil,false,e};defer get(user,"DestroyWindow",owner)
 }
 if !waitFor(time.Second,func()bool{return get(user,"OpenClipboard",owner)!=0}){return nil,false,errors.New("clipboard busy")};defer get(user,"CloseClipboard")
 if q.Action=="write"{
  b,e:=wide(s);if e!=nil{return nil,false,e};h,e:=checked(kernel,"GlobalAlloc",2,uintptr(len(b)*2));if e!=nil{return nil,false,e}
  transferred:=false;defer func(){if !transferred{get(kernel,"GlobalFree",h)}}()
  p,e:=checked(kernel,"GlobalLock",h);if e!=nil{return nil,false,e};copy(unsafe.Slice((*uint16)(unsafe.Pointer(p)),len(b)),b);get(kernel,"GlobalUnlock",h)
  if _,e=checked(user,"EmptyClipboard");e!=nil{return nil,false,e};if _,e=checked(user,"SetClipboardData",13,h);e!=nil{return nil,false,e};transferred=true
 }
 h,e:=checked(user,"GetClipboardData",13);if e!=nil{return nil,false,e};size:=get(kernel,"GlobalSize",h);if size<2||size>262144{return nil,false,errors.New("unsupported clipboard length")}
 p,e:=checked(kernel,"GlobalLock",h);if e!=nil{return nil,false,e};defer get(kernel,"GlobalUnlock",h)
 actual:=syscall.UTF16ToString(unsafe.Slice((*uint16)(unsafe.Pointer(p)),int(size/2)))
 return map[string]any{"text":actual,"sequence":get(user,"GetClipboardSequenceNumber")},q.Action=="read"||actual==s,nil
}

type waveHeader struct{Data uintptr;Length,Recorded uint32;User uintptr;Flags,Loops uint32;Next,Reserved uintptr}
func mm(name string,args ...any)error{if e:=winmm.NewProc(name).Find();e!=nil{return e};v,e:=call(winmm,name,args...);if v!=0{return fmt.Errorf("%s MMRESULT %d: %v",name,v,e)};return nil}
func audio(a Args,root string)(map[string]any,bool,error){
 sec,e:=a.Int("seconds",1,10,true,3);if e!=nil{return nil,false,e};name,e:=a.Text("path",4096,true);if e!=nil{return nil,false,e};if name==""{id,e:=newID();if e!=nil{return nil,false,e};name="mic-"+id+".wav"};if !strings.EqualFold(filepath.Ext(name),".wav"){return nil,false,errors.New("wav required")}
 p,e:=Workspace(root,name);if e!=nil{return nil,false,e}
 fmtbuf:=make([]byte,18);binary.LittleEndian.PutUint16(fmtbuf,1);binary.LittleEndian.PutUint16(fmtbuf[2:],1);binary.LittleEndian.PutUint32(fmtbuf[4:],16000);binary.LittleEndian.PutUint32(fmtbuf[8:],32000);binary.LittleEndian.PutUint16(fmtbuf[12:],2);binary.LittleEndian.PutUint16(fmtbuf[14:],16)
 // Native allocation for asynchronous WinMM ownership; no Go heap pointers
 // retained by the driver.
 size:=uintptr(sec*32000);mem,e:=checked(kernel,"VirtualAlloc",0,size+unsafe.Sizeof(waveHeader{}),0x3000,4);if e!=nil{return nil,false,e};safeFree:=true;defer func(){if safeFree{get(kernel,"VirtualFree",mem,0,0x8000)}}()
 hdr:=(*waveHeader)(unsafe.Pointer(mem));hdr.Data=mem+unsafe.Sizeof(waveHeader{});hdr.Length=uint32(size)
 var handle uintptr;if e=mm("waveInOpen",ptr(&handle),0xffffffff,ptr(&fmtbuf[0]),0,0,0);e!=nil{return nil,false,e};runtime.KeepAlive(fmtbuf)
 defer func(){if mm("waveInClose",handle)!=nil{safeFree=false}}()
 if e=mm("waveInPrepareHeader",handle,mem,unsafe.Sizeof(*hdr));e!=nil{return nil,false,e}
 defer func(){if mm("waveInUnprepareHeader",handle,mem,unsafe.Sizeof(*hdr))!=nil{safeFree=false}}()
 if e=mm("waveInAddBuffer",handle,mem,unsafe.Sizeof(*hdr));e!=nil{return nil,false,e};defer func(){if mm("waveInReset",handle)!=nil{safeFree=false}}()
 if e=mm("waveInStart",handle);e!=nil{return nil,false,e}
 if !waitFor(time.Duration(sec+3)*time.Second,func()bool{return hdr.Flags&1!=0}){return nil,false,errors.New("audio capture timeout")}
 n:=int(hdr.Recorded);if n<=0||n>int(size)||n%2!=0{return nil,false,errors.New("invalid PCM count")}
 data:=make([]byte,44+n);copy(data,"RIFF");binary.LittleEndian.PutUint32(data[4:],uint32(36+n));copy(data[8:],"WAVEfmt ");binary.LittleEndian.PutUint32(data[16:],16);copy(data[20:],fmtbuf[:16]);copy(data[36:],"data");binary.LittleEndian.PutUint32(data[40:],uint32(n));copy(data[44:],unsafe.Slice((*byte)(unsafe.Pointer(hdr.Data)),n))
 hash,e:=writeNew(p,data);return map[string]any{"path":p,"sha256":hash,"frames":n/2,"sample_rate":16000,"source":"default microphone","audible_content_verified":false},e==nil,e
}

// SmokeFixture is a disposable native EDIT window. It contains no user data.
// The private fixture executable is never needed by the integration.
func SmokeFixture()error{
 runtime.LockOSThread();defer runtime.UnlockOSThread()
 class,_:=wide("EDIT");empty,_:=wide("")
 // WS_OVERLAPPEDWINDOW | WS_VISIBLE | ES_MULTILINE
 h,e:=checked(user,"CreateWindowExW",0,ptr(&class[0]),ptr(&empty[0]),0x10cf0004,100,100,560,220,0,0,get(kernel,"GetModuleHandleW",0),0)
 if e!=nil{return e}
 defer get(user,"DestroyWindow",h)
 type msg struct{HWND uintptr;Message uint32;WParam,LParam uintptr;Time uint32;Pt point;Private uint32}
 var m msg
 until:=time.Now().Add(60*time.Second)
 for get(user,"IsWindow",h)!=0&&time.Now().Before(until){
  for get(user,"PeekMessageW",ptr(&m),0,0,0,1)!=0{
   if m.Message==0x12{return nil}
   get(user,"TranslateMessage",ptr(&m));get(user,"DispatchMessageW",ptr(&m))
  };time.Sleep(10*time.Millisecond)
 }
 return nil
}

// Package winbridge exposes the same typed operation contract to standalone
// Windows executables and Go callers. It does not invoke language models.
package winbridge

import (
 "bytes"
 "crypto/rand"
 "crypto/sha256"
 "encoding/hex"
 "encoding/json"
 "errors"
 "fmt"
 "io"
 "os"
 "path/filepath"
 "strings"
 "time"
)

const MaxRequest = 65536
type Request struct {
 ID string `json:"id"`
 Tool string `json:"tool"`
 Action string `json:"action"`
 Args json.RawMessage `json:"args"`
}
type Result struct {
 ID string `json:"id"`
 Tool string `json:"tool"`
 Action string `json:"action"`
 Status string `json:"status"`
 Data map[string]any `json:"data,omitempty"`
 Error string `json:"error,omitempty"`
 Operation string `json:"operation,omitempty"`
 PhaseBits []int `json:"phase_bits"`
 Gate int `json:"gate"`
 Postcheck int `json:"postcheck"`
 ElapsedMS float64 `json:"elapsed_ms"`
 StageNS map[string]int64 `json:"stage_ns"`
 WorkingSetBefore *uint64 `json:"working_set_before_bytes"`
 WorkingSetAfter *uint64 `json:"working_set_after_bytes"`
 ModelCalls int `json:"model_calls"`
 AuditSHA256 string `json:"audit_sha256,omitempty"`
 NativeStatus string `json:"native_status,omitempty"`
}

// These operations are the only dispatch authority. No arbitrary command lines.
var Actions=map[string]map[string][]string{
 "mouse":{"move":{"x","y"},"click":{"x","y","hwnd","pid","button","expect"}},
 "keyboard":{"type":{"hwnd","pid","text","expect"},"key":{"hwnd","pid","vk","expect"}},
 "screen":{"capture":{"path"}},
 "window_detect":{"list":{"hwnd"},"find":{"hwnd","title","class_name","pid"}},
 "window_focus":{"activate":{"hwnd","pid"}},
 "process":{"open":{"path"},"close":{"hwnd","pid"}},
 "filesystem":{"read":{"path"},"stat":{"path"},"write_new":{"path","text"}},
 "clipboard":{"read":{},"write":{"text"}},
 "audio":{"record":{"path","seconds"}},
 "ipc":{"ping":{}},
}

func Decode(r io.Reader)(Request,error){
 var q Request
 b,e:=io.ReadAll(io.LimitReader(r,MaxRequest+1));if e!=nil{return q,e}
 if len(b)>MaxRequest{return q,errors.New("request too large")}
 // Reject duplicate keys recursively, not silently take the last value.
 d:=json.NewDecoder(bytes.NewReader(b));if e=unique(d);e!=nil{return q,e}
 if _,e=d.Token();e!=io.EOF{return q,errors.New("expected exactly one JSON object")}
 d=json.NewDecoder(bytes.NewReader(b));d.DisallowUnknownFields()
 e=d.Decode(&q);return q,e
}
func unique(d *json.Decoder)error{
 t,e:=d.Token();if e!=nil{return e}
 switch t {
 case json.Delim('{'):
  seen:=map[string]bool{}
  for d.More(){k,e:=d.Token();if e!=nil{return e};s,ok:=k.(string);if !ok||seen[s]{return errors.New("duplicate or invalid JSON key")};seen[s]=true;if e=unique(d);e!=nil{return e}}
  _,e=d.Token();return e
 case json.Delim('['):
  for d.More(){if e=unique(d);e!=nil{return e}};_,e=d.Token();return e
 }
 return nil
}
func ValidID(s string)bool{
 if len(s)<1||len(s)>64{return false}
 for _,r:=range s{if !(r>='a'&&r<='z'||r>='A'&&r<='Z'||r>='0'&&r<='9'||strings.ContainsRune("_.-",r)){return false}}
 return true
}

type Args map[string]json.RawMessage
func (a Args) Text(k string, max int, optional bool)(string,error){
 v,ok:=a[k];if !ok&&optional{return "",nil}
 var s string
 if !ok||json.Unmarshal(v,&s)!=nil||bytes.Equal(v,[]byte("null"))||len(s)>max||strings.ContainsRune(s,0){return "",fmt.Errorf("invalid %s",k)}
 return s,nil
}
func (a Args) Int(k string,lo,hi int64,optional bool,def int64)(int64,error){
 v,ok:=a[k];if !ok&&optional{return def,nil};var n int64
 if !ok||bytes.Equal(v,[]byte("null"))||json.Unmarshal(v,&n)!=nil||n<lo||n>hi{return 0,fmt.Errorf("invalid %s",k)};return n,nil
}
func (a Args) Handle(k string,optional bool)(uintptr,error){
 v,ok:=a[k];if !ok&&optional{return 0,nil};var n uint64
 if !ok||json.Unmarshal(v,&n)!=nil||n==0||uint64(uintptr(n))!=n{return 0,fmt.Errorf("invalid %s",k)};return uintptr(n),nil
}
func validate(q Request,bound string)(Args,error){
 if !ValidID(q.ID){return nil,errors.New("invalid request ID")}
 if bound==""||bound!=q.Tool{return nil,errors.New("capability denied: executable is bound to another tool")}
 acts,ok:=Actions[q.Tool];if !ok{return nil,errors.New("unknown tool")}
 fields,ok:=acts[q.Action];if !ok{return nil,errors.New("unknown action")}
 a:=Args{};if len(q.Args)>0{if e:=json.Unmarshal(q.Args,&a);e!=nil||a==nil{return nil,errors.New("args must be an object")}}
 allowed:=map[string]bool{};for _,f:=range fields{allowed[f]=true};for k:=range a{if !allowed[k]{return nil,fmt.Errorf("unexpected argument %s",k)}}
 // Required fields and typed validation before any native mutation.
 for _,k:=range []string{"x","y"}{if q.Tool=="mouse"{if _,e:=a.Int(k,-32768,32767,false,0);e!=nil{return nil,e}}}
 if q.Tool=="keyboard"||q.Tool=="window_focus"||q.Tool=="process"&&q.Action=="close"||q.Tool=="mouse"&&q.Action=="click"{if _,e:=a.Handle("hwnd",false);e!=nil{return nil,e}}
 if _,ok:=a["pid"];ok{if _,e:=a.Int("pid",1,4294967295,false,0);e!=nil{return nil,e}}
 if q.Tool=="filesystem"||q.Tool=="process"&&q.Action=="open"{if _,e:=a.Text("path",4096,false);e!=nil{return nil,e}}
 if q.Action=="type"||q.Action=="write"||q.Action=="write_new"{s,e:=a.Text("text",32768,false);if e!=nil{return nil,e};if q.Action=="type"&&(s==""||len(s)>4096){return nil,errors.New("invalid keyboard text length")}}
 if q.Action=="key"{if _,e:=a.Int("vk",1,254,false,0);e!=nil{return nil,e}}
 if q.Tool=="audio"{if _,e:=a.Int("seconds",1,10,true,3);e!=nil{return nil,e}}
 if q.Tool=="screen"||q.Tool=="audio"{if _,ok:=a["path"];!ok{id,e:=newID();if e!=nil{return nil,e};name:="screen-"+id+".bmp";if q.Tool=="audio"{name="mic-"+id+".wav"};a["path"],_=json.Marshal(name)}}
 return a,nil
}

func digest(b []byte)string{h:=sha256.Sum256(b);return hex.EncodeToString(h[:])}
func newID()(string,error){b:=make([]byte,16);if _,e:=rand.Read(b);e!=nil{return "",e};return hex.EncodeToString(b),nil}

// Workspace confines files to a caller-selected trusted directory. It is not
// a security sandbox against concurrent replacement of directory entries.
func Workspace(root,name string)(string,error){
 if name==""||filepath.IsAbs(name)||filepath.VolumeName(name)!=""{return "",errors.New("workspace-relative path required")}
 p:=filepath.Join(root,name);rel,e:=filepath.Rel(root,p)
 if e!=nil||rel=="."||rel==".."||strings.HasPrefix(rel,".."+string(os.PathSeparator)){return "",errors.New("path outside workspace")}
 if strings.EqualFold(strings.Split(rel,string(os.PathSeparator))[0],"go-audit"){return "",errors.New("reserved path")}
 parent,e:=filepath.EvalSymlinks(filepath.Dir(p));if e!=nil{return "",e}
 rel,e=filepath.Rel(root,parent);if e!=nil||rel==".."||strings.HasPrefix(rel,".."+string(os.PathSeparator)){return "",errors.New("parent outside workspace")}
 p=filepath.Join(parent,filepath.Base(p))
 if fi,e:=os.Lstat(p);e==nil&&fi.Mode()&os.ModeSymlink!=0{return "",errors.New("symlink rejected")}
 return p,nil
}
func writeNew(path string,data []byte)(string,error){
 f,e:=os.CreateTemp(filepath.Dir(path),".zti-*");if e!=nil{return "",e};tmp:=f.Name();defer os.Remove(tmp)
 if _,e=f.Write(data);e!=nil{f.Close();return "",e};if e=f.Sync();e!=nil{f.Close();return "",e};if e=f.Close();e!=nil{return "",e}
 // os.Link publishes atomically without overwriting; requires filesystem
 // hard-link support (e.g. NTFS). Do not silently downgrade.
 if e=os.Link(tmp,path);e!=nil{return "",e}
 actual,e:=os.ReadFile(path);if e!=nil{return "",e};if !bytes.Equal(actual,data){return "",errors.New("readback mismatch")};return digest(actual),nil
}

type Native interface {
 Memory() *uint64
 Capture(Request,Args,string)(map[string]any,error)
 Execute(Request,Args,string)(map[string]any,bool,error)
}
func Run(root,bound string,q Request,n Native)(r Result){
 r=Result{ID:q.ID,Tool:q.Tool,Action:q.Action,Status:"failed",PhaseBits:[]int{},StageNS:map[string]int64{}}
 start:=time.Now();defer func(){r.ElapsedMS=float64(time.Since(start).Nanoseconds())/1e6}()
 fail:=func(e error)Result{r.Error=e.Error();return r}
 a,e:=validate(q,bound);if e!=nil{r.PhaseBits=append(r.PhaseBits,0);return fail(e)}
 root,e=filepath.Abs(root);if e!=nil{return fail(e)}
 if e=os.MkdirAll(root,0700);e!=nil{return fail(e)}
 root,e=filepath.EvalSymlinks(root);if e!=nil{return fail(e)}
 if locker,ok:=n.(interface{Lock(Request)(func(),error)});ok{unlock,e:=locker.Lock(q);if e!=nil{return fail(e)};defer unlock()}
 t:=time.Now();r.WorkingSetBefore=n.Memory();z,e:=n.Capture(q,a,root);r.StageNS["capture"]=time.Since(t).Nanoseconds()
 if e!=nil{r.PhaseBits=append(r.PhaseBits,0);return fail(e)}
 r.PhaseBits=append(r.PhaseBits,1,1,1)
 id,e:=newID();if e!=nil{return fail(e)};r.Operation=id
 auditDir:=filepath.Join(root,"go-audit");if e=os.MkdirAll(auditDir,0700);e!=nil{return fail(e)}
 // Only metadata is logged, not args, text, screenshots, audio or clipboard.
 intent,_:=json.Marshal(map[string]any{"operation":id,"id":q.ID,"tool":q.Tool,"action":q.Action,"pre_state":z,"phase_bits":[]int{1,1,1,1}})
 t=time.Now();ih,e:=writeNew(filepath.Join(auditDir,id+".intent.json"),intent);r.StageNS["intent"]=time.Since(t).Nanoseconds()
 if e!=nil{r.PhaseBits=append(r.PhaseBits,0);return fail(e)}
 r.PhaseBits=append(r.PhaseBits,1);r.Gate=1
 t=time.Now();data,verified,e:=n.Execute(q,a,root);r.StageNS["native_with_readback"]=time.Since(t).Nanoseconds();r.Data=data
 r.WorkingSetAfter=n.Memory()
 if e!=nil{r.Error=e.Error()}else if verified{r.Status="verified";r.Postcheck=1}else{r.Status="unverified"}
 meta:=map[string]any{"operation":id,"id":q.ID,"tool":q.Tool,"action":q.Action,"status":r.Status,"gate":r.Gate,"postcheck":r.Postcheck,"phase_bits":r.PhaseBits,"intent_sha256":ih,"stage_ns":r.StageNS,"working_set_before_bytes":r.WorkingSetBefore,"working_set_after_bytes":r.WorkingSetAfter,"model_calls":0,"elapsed_ms":float64(time.Since(start).Nanoseconds())/1e6}
 if e!=nil{meta["error_type"]=fmt.Sprintf("%T",e)};out,_:=json.Marshal(meta);t=time.Now();r.AuditSHA256,e=writeNew(filepath.Join(auditDir,id+".result.json"),out);r.StageNS["journal"]=time.Since(t).Nanoseconds()
 if e!=nil{r.NativeStatus=r.Status;r.Status="failed";r.Error="audit publication failed: "+e.Error()}
 return r
}

func fileOperation(q Request,a Args,root string)(map[string]any,bool,error){
 name,e:=a.Text("path",4096,false);if e!=nil{return nil,false,e};p,e:=Workspace(root,name);if e!=nil{return nil,false,e}
 switch q.Action{
 case "stat":s,e:=os.Stat(p);if e!=nil{return nil,false,e};return map[string]any{"bytes":s.Size(),"is_file":s.Mode().IsRegular()},true,nil
 case "read":
  f,e:=os.Open(p);if e!=nil{return nil,false,e};defer f.Close()
  st,e:=f.Stat();if e!=nil||!st.Mode().IsRegular(){return nil,false,errors.New("regular file required")}
  b,e:=io.ReadAll(io.LimitReader(f,131073));if e!=nil||len(b)>131072{return nil,false,errors.New("file read failed or exceeds limit")}
  return map[string]any{"base64":b,"bytes":len(b),"sha256":digest(b)},true,nil
 case "write_new":s,e:=a.Text("text",32768,false);if e!=nil{return nil,false,e};h,e:=writeNew(p,[]byte(s));return map[string]any{"sha256":h,"bytes":len(s)},e==nil,e
 }
 return nil,false,errors.New("unknown file action")
}

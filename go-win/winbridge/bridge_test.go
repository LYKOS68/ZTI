package winbridge

import (
 "encoding/json"
 "os"
 "path/filepath"
 "strings"
 "testing"
)
type fake struct{calls int}
func (*fake) Memory()*uint64{v:=uint64(123);return &v}
func (*fake) Capture(Request,Args,string)(map[string]any,error){return map[string]any{"test":true},nil}
func (f *fake) Execute(Request,Args,string)(map[string]any,bool,error){f.calls++;return map[string]any{"test":true},true,nil}
func TestDecode(t *testing.T){
 for _,bad:=range []string{`{"id":"a","id":"b","tool":"ipc","action":"ping"}`,`{"id":"a","tool":"ipc","action":"ping","extra":1}`,`{}{}`,`{"id":"a","tool":"ipc","action":"ping","args":{"x":1,"x":2}}`}{
  if _,e:=Decode(strings.NewReader(bad));e==nil{t.Fatalf("accepted %s",bad)}
 }
 q,e:=Decode(strings.NewReader(`{"id":"a","tool":"ipc","action":"ping","args":{}}`));if e!=nil||q.ID!="a"{t.Fatal(q,e)}
}
func TestCapabilityDenial(t *testing.T){
 f:=&fake{};r:=Run(t.TempDir(),"ipc",Request{ID:"a",Tool:"process",Action:"open",Args:json.RawMessage(`{"path":"notepad.exe"}`)},f)
 if r.Gate!=0||f.calls!=0||r.Status!="failed"{t.Fatal(r)}
}
func TestDurableIntentAndResult(t *testing.T){
 f:=&fake{};root:=t.TempDir();r:=Run(root,"ipc",Request{ID:"a",Tool:"ipc",Action:"ping"},f)
 if r.Status!="verified"||r.Postcheck!=1||r.Gate!=1||f.calls!=1{t.Fatal(r)}
 b,e:=os.ReadFile(filepath.Join(root,"go-audit",r.Operation+".result.json"));if e!=nil||digest(b)!=r.AuditSHA256{t.Fatal(e)}
}
func TestNoOverwrite(t *testing.T){
 p:=filepath.Join(t.TempDir(),"file");h,e:=writeNew(p,[]byte("original"));if e!=nil||h!=digest([]byte("original")){t.Fatal(h,e)}
 if _,e=writeNew(p,[]byte("replacement"));e==nil{t.Fatal("overwritten")}
 b,e:=os.ReadFile(p);if e!=nil||string(b)!="original"{t.Fatal(e)}
}
func TestWorkspaceTraversal(t *testing.T){
 root:=t.TempDir();if _,e:=Workspace(root,"../escape");e==nil{t.Fatal("traversal accepted")};if _,e:=Workspace(root,"go-audit/proof");e==nil{t.Fatal("audit path accepted")}
}

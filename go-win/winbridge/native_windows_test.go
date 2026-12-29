//go:build windows

package winbridge
import("encoding/json";"testing";"unsafe")
func TestWindowsABI(t *testing.T){if unsafe.Sizeof(input{})!=40||unsafe.Sizeof(shellInfo{})!=112||unsafe.Sizeof(waveHeader{})!=48||unsafe.Sizeof(counters{})!=72{t.Fatal("Win64 ABI mismatch")}}
func TestNativeFileAndRAM(t *testing.T){
 n,e:=NewSystem();if e!=nil{t.Fatal(e)};if n.Memory()==nil{t.Fatal("GetProcessMemoryInfo failed")}
 r:=Run(t.TempDir(),"filesystem",Request{ID:"a",Tool:"filesystem",Action:"write_new",Args:json.RawMessage(`{"path":"proof.txt","text":"native test"}`)},n)
 if r.Status!="verified"||r.WorkingSetBefore==nil||r.WorkingSetAfter==nil{t.Fatal(r)}
}

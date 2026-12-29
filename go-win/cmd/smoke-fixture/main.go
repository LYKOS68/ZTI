package main
import("fmt";"os";"github.com/LYKOS68/ZTI/windows/winbridge")
func main(){if e:=winbridge.SmokeFixture();e!=nil{fmt.Fprintln(os.Stderr,e);os.Exit(1)}}

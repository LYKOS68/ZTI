package main

import (
 "encoding/json"
 "flag"
 "fmt"
 "os"
 "github.com/LYKOS68/ZTI/windows/winbridge"
)

// Set by go build -ldflags "-X main.boundTool=<tool>".
var boundTool string
func main(){
 workspace:=flag.String("workspace","","trusted local directory")
 flag.Parse()
 q,e:=winbridge.Decode(os.Stdin)
 if e!=nil{emit(winbridge.Result{ID:q.ID,Tool:q.Tool,Action:q.Action,Status:"failed",Error:e.Error()});os.Exit(1)}
 if *workspace==""||boundTool==""{emit(winbridge.Result{ID:q.ID,Tool:q.Tool,Action:q.Action,Status:"failed",Error:"workspace and build-time tool binding required"});os.Exit(1)}
 n,e:=winbridge.NewSystem();if e!=nil{emit(winbridge.Result{ID:q.ID,Tool:q.Tool,Action:q.Action,Status:"failed",Error:e.Error()});os.Exit(1)}
 r:=winbridge.Run(*workspace,boundTool,q,n);emit(r);if r.Status=="failed"{os.Exit(1)}
}
func emit(r winbridge.Result){if e:=json.NewEncoder(os.Stdout).Encode(r);e!=nil{fmt.Fprintln(os.Stderr,e);os.Exit(1)}}

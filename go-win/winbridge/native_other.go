//go:build !windows

package winbridge
import "errors"
type System struct{}
func NewSystem()(*System,error){return nil,errors.New("native execution requires Windows")}
func (*System) Memory()*uint64{return nil}
func (*System) Capture(Request,Args,string)(map[string]any,error){return nil,errors.New("Windows required")}
func (*System) Execute(Request,Args,string)(map[string]any,bool,error){return nil,false,errors.New("Windows required")}
func SmokeFixture()error{return errors.New("Windows required")}

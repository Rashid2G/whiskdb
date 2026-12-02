package spacetimedb

import (
	"go.k6.io/k6/js/modules"
)

func init() {
	modules.Register("k6/x/spacetimedb", new(RootModule))
}

type RootModule struct{}

func (*RootModule) NewModuleInstance(vu modules.VU) modules.Instance {
	return &ModuleInstance{vu: vu}
}

type ModuleInstance struct {
	vu modules.VU
}

func (m *ModuleInstance) Exports() modules.Exports {
	return modules.Exports{
		Default: m,
	}
}

func (m *ModuleInstance) Connect(wsURL string, token string) (*Client, error) {
	return NewClient(wsURL, token)
}

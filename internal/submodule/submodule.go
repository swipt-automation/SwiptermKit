package submodule

import (
	"os"
	"os/exec"
	"path/filepath"

	"github.com/sagernet/sing/common"
	"github.com/swipt-automation/SwiptermKit/internal/tool"
)

// Checkout checks out those of the submodules at paths that are not checked out yet. A submodule that is keeps its state.
func Checkout(paths ...string) error {
	missing := common.Filter(paths, func(path string) bool {
		_, err := os.Stat(filepath.Join(path, ".git"))
		return err != nil
	})
	if len(missing) == 0 {
		return nil
	}
	return tool.Run(exec.Command("git", append([]string{"submodule", "update", "--init", "--"}, missing...)...))
}

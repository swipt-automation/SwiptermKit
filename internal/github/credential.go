package github

import (
	"os"
	"os/exec"
	"strings"

	E "github.com/sagernet/sing/common/exceptions"
	"github.com/swipt-automation/SwiptermKit/internal/tool"
)

func accessToken() (string, error) {
	token := os.Getenv("GITHUB_TOKEN")
	if token != "" {
		return token, nil
	}
	command := exec.Command("git", "credential", "fill")
	command.Env = append(os.Environ(), "GIT_TERMINAL_PROMPT=0")
	command.Stdin = strings.NewReader("protocol=https\nhost=github.com\n\n")
	credential, err := tool.Output(command)
	if err != nil {
		return "", E.Cause(err, "no GITHUB_TOKEN and no git credential for github.com")
	}
	for line := range strings.Lines(credential) {
		password, found := strings.CutPrefix(line, "password=")
		if found {
			return strings.TrimSpace(password), nil
		}
	}
	return "", E.New("no GITHUB_TOKEN and no git credential for github.com")
}

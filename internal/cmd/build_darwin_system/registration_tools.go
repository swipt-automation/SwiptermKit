package main

import (
	_ "embed"
	"os"
	"path/filepath"
)

//go:embed source/registration/lsregister.m
var lsregisterSource []byte

const launchServicesFramework = "System/Library/Frameworks/CoreServices.framework/Versions/A/Frameworks/LaunchServices.framework"

var registrationTools = []pkg{{
	name: "lsregister",
	build: func(b *builder, directory, root string) error {
		err := os.WriteFile(filepath.Join(directory, "lsregister.m"), lsregisterSource, 0o644)
		if err == nil {
			err = b.compileTool(directory, root, launchServicesFramework+"/Versions/A/Support/lsregister",
				"-std=gnu2x", "-fobjc-arc", "lsregister.m", "-framework", "CoreServices", "-framework", "Foundation")
		}
		if err != nil {
			return err
		}
		return os.Symlink("Versions/Current/Support", filepath.Join(root, launchServicesFramework, "Support"))
	},
	ship: []string{launchServicesFramework + "/Versions/A/Support/lsregister", launchServicesFramework + "/Support"},
}}

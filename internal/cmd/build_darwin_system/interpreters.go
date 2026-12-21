package main

import (
	"path/filepath"
	"strings"
)

// Keep the interpreter and the modules it builds together. A Mac's /usr/bin/perl
// is a version selector and its XS modules belong to that Mac's system volume.
var perlPackage = pkg{
	name:   "perl",
	source: appleSource("perl-175"),
	build: func(b *builder, directory, root string) error {
		const release = "perl-5.34.1"
		err := b.command(directory, nil, "tar", "-xzf", "5.34/"+release+".tar.gz")
		if err != nil {
			return err
		}
		src := filepath.Join(directory, release)
		err = b.command(src, b.compilerEnvironment(), "/bin/sh", "Configure", "-des",
			"-Dcc="+b.cc, "-Dld="+b.cc, "-Dccflags="+strings.Join(b.cflags, " "), "-Dldflags="+b.ldflags(),
			"-Dprefix=/usr", "-Dprivlib=/System/Library/Perl/5.34", "-Dsitelib=/Library/Perl/5.34",
			"-Dsiteprefix=/usr/local", "-Duseithreads", "-Uuseshrplib", "-Uinstallusrbinperl",
			"-Dinc_version_list=none", "-Dman1dir=none", "-Dman3dir=none", "-Dlocincpth=", "-Dloclibpth=")
		if err == nil {
			err = b.make(src)
		}
		if err == nil {
			err = b.make(src, "install", "DESTDIR="+root)
		}
		if err != nil {
			return err
		}
		return hardlink(root, "usr/bin/perl", "usr/bin/perl5.34")
	},
	ship: []string{"usr/bin/*", "System/Library/Perl/"},
}

var rubyPackage = pkg{
	name:   "ruby",
	source: appleSource("ruby-175"),
	build: func(b *builder, directory, root string) error {
		src := filepath.Join(directory, "ruby")
		err := b.configure(src, "--prefix=/usr", "--enable-shared", "--disable-install-doc",
			"--with-sitedir=/Library/Ruby/Site", "--with-openssl-dir="+b.deps, "--without-gmp",
			"--disable-dtrace", "--disable-werror", "--with-out-ext=tk")
		if err == nil {
			err = b.make(src, "RUBY_CODESIGN=-")
		}
		if err == nil {
			err = b.make(src, "install", "RUBY_CODESIGN=-", "DESTDIR="+root)
		}
		return err
	},
	ship: []string{"usr/bin/*", "usr/lib/libruby*", "usr/lib/ruby/"},
}

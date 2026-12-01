// lint runs the repo's formatters and static analyzers. Run it inside `nix develop`
// from anywhere in the repo:
//
//	go run ./tools/lint                 # all checks
//	go run ./tools/lint tidy analyzer   # selected checks
//	go run ./tools/lint -fix format go  # apply clang-format / gofmt
//
// Checks:
//
//	format    clang-format --dry-run on main/*.{c,h}           (-fix: rewrite)
//	tidy      clang-tidy (esp-clang, Xtensa target) on main/*.c using a translated
//	          copy of build/compile_commands.json
//	analyzer  GCC -fanalyzer: re-runs the real build command for each main/*.c
//	go        gofmt, go vet, staticcheck for every module in go.work (-fix: gofmt -w)
//
// tidy and analyzer need build/compile_commands.json (`idf.py build` or `idf.py reconfigure`).
package main

import (
	"bufio"
	"bytes"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"slices"
	"strings"
	"sync"
)

var (
	fix  = flag.Bool("fix", false, "apply fixes where the tool can (format, go)")
	jobs = flag.Int("j", runtime.NumCPU(), "parallel jobs for tidy/analyzer")
	root string
)

type check struct {
	name string
	run  func() error
}

func main() {
	flag.Usage = func() {
		fmt.Fprintln(os.Stderr, "usage: lint [-fix] [-j N] [format|tidy|analyzer|go ...]")
		flag.PrintDefaults()
	}
	flag.Parse()

	var err error
	if root, err = findRoot(); err != nil {
		fatal(err)
	}
	checks := []check{
		{"format", runFormat},
		{"tidy", runTidy},
		{"analyzer", runAnalyzer},
		{"go", runGo},
	}
	want := flag.Args()
	for _, w := range want {
		if !slices.ContainsFunc(checks, func(c check) bool { return c.name == w }) {
			fatal(fmt.Errorf("unknown check %q", w))
		}
	}

	var failed []string
	for _, c := range checks {
		if len(want) > 0 && !slices.Contains(want, c.name) {
			continue
		}
		fmt.Printf("== %s\n", c.name)
		if err := c.run(); err != nil {
			fmt.Printf("FAIL %s: %v\n", c.name, err)
			failed = append(failed, c.name)
		} else {
			fmt.Printf("ok   %s\n", c.name)
		}
	}
	if len(failed) > 0 {
		fmt.Printf("failed: %s\n", strings.Join(failed, ", "))
		os.Exit(1)
	}
}

func fatal(err error) {
	fmt.Fprintln(os.Stderr, "lint:", err)
	os.Exit(2)
}

func findRoot() (string, error) {
	dir, err := os.Getwd()
	if err != nil {
		return "", err
	}
	for {
		if _, err := os.Stat(filepath.Join(dir, "go.work")); err == nil {
			return dir, nil
		}
		parent := filepath.Dir(dir)
		if parent == dir {
			return "", errors.New("repo root (go.work) not found")
		}
		dir = parent
	}
}

func cSources(exts ...string) []string {
	var out []string
	for _, e := range exts {
		m, _ := filepath.Glob(filepath.Join(root, "main", "*"+e))
		out = append(out, m...)
	}
	slices.Sort(out)
	return out
}

func need(tool string) error {
	if _, err := exec.LookPath(tool); err != nil {
		return fmt.Errorf("%s not on PATH (run inside `nix develop`)", tool)
	}
	return nil
}

// run executes a command in dir, streaming output; returns combined output too.
func run(dir string, name string, args ...string) ([]byte, error) {
	cmd := exec.Command(name, args...)
	cmd.Dir = dir
	out, err := cmd.CombinedOutput()
	return out, err
}

// ---------------------------------------------------------------- format

func runFormat() error {
	if err := need("clang-format"); err != nil {
		return err
	}
	files := cSources(".c", ".h")
	args := []string{"--dry-run", "-Werror"}
	if *fix {
		args = []string{"-i"}
	}
	out, err := run(root, "clang-format", append(args, files...)...)
	os.Stdout.Write(out)
	if err != nil {
		n := bytes.Count(out, []byte("error: code should be clang-formatted"))
		return fmt.Errorf("%d formatting issue(s); `go run ./tools/lint -fix format`", n)
	}
	return nil
}

// ---------------------------------------------------------------- compile db

type ccEntry struct {
	Directory string   `json:"directory"`
	Command   string   `json:"command,omitempty"`
	Arguments []string `json:"arguments,omitempty"`
	File      string   `json:"file"`
	Output    string   `json:"output,omitempty"`
}

// mainEntries returns the compile db entries for main/*.c, argv already split.
func mainEntries() ([]ccEntry, error) {
	path := filepath.Join(root, "build", "compile_commands.json")
	data, err := os.ReadFile(path)
	if err != nil {
		return nil, fmt.Errorf("%w (run `idf.py reconfigure` first)", err)
	}
	var db []ccEntry
	if err := json.Unmarshal(data, &db); err != nil {
		return nil, fmt.Errorf("%s: %w", path, err)
	}
	mainDir := filepath.Join(root, "main") + string(filepath.Separator)
	var out []ccEntry
	for _, e := range db {
		if !strings.HasPrefix(e.File, mainDir) {
			continue
		}
		if len(e.Arguments) == 0 {
			e.Arguments = splitCommand(e.Command)
		}
		e.Command = ""
		out = append(out, e)
	}
	if len(out) == 0 {
		return nil, errors.New("no main/*.c entries in compile_commands.json")
	}
	return out, nil
}

// splitCommand splits a CMake/Ninja command line (double quotes, backslash escapes).
func splitCommand(s string) []string {
	var args []string
	var cur strings.Builder
	inQ, have := false, false
	for i := 0; i < len(s); i++ {
		c := s[i]
		switch {
		case c == '\\' && i+1 < len(s):
			i++
			cur.WriteByte(s[i])
			have = true
		case c == '"':
			inQ = !inQ
			have = true
		case (c == ' ' || c == '\t') && !inQ:
			if have {
				args = append(args, cur.String())
				cur.Reset()
				have = false
			}
		default:
			cur.WriteByte(c)
			have = true
		}
	}
	if have {
		args = append(args, cur.String())
	}
	return args
}

// expandResponseFiles inlines @file arguments (IDF keeps toolchain flags such as
// -specs=picolibc.specs in build/toolchain/cflags).
func expandResponseFiles(dir string, argv []string) []string {
	var out []string
	for _, a := range argv {
		if !strings.HasPrefix(a, "@") {
			out = append(out, a)
			continue
		}
		path := a[1:]
		if !filepath.IsAbs(path) {
			path = filepath.Join(dir, path)
		}
		data, err := os.ReadFile(path)
		if err != nil {
			out = append(out, a)
			continue
		}
		out = append(out, splitCommand(strings.ReplaceAll(string(data), "\n", " "))...)
	}
	return out
}

// parallel runs fn over entries with *jobs workers, returning outputs in order.
func parallel(entries []ccEntry, fn func(ccEntry) ([]byte, error)) ([][]byte, []error) {
	outs := make([][]byte, len(entries))
	errs := make([]error, len(entries))
	sem := make(chan struct{}, max(*jobs, 1))
	var wg sync.WaitGroup
	for i, e := range entries {
		wg.Add(1)
		sem <- struct{}{}
		go func() {
			defer wg.Done()
			defer func() { <-sem }()
			outs[i], errs[i] = fn(e)
		}()
	}
	wg.Wait()
	return outs, errs
}

// ---------------------------------------------------------------- clang-tidy

// gccSysIncludes returns the libc include dirs GCC searches (picolibc etc.), minus
// GCC's own builtin headers, which clang replaces with its resource dir.
func gccSysIncludes(gcc string, specs []string) ([]string, error) {
	args := append(append([]string{}, specs...), "-E", "-v", "-x", "c", os.DevNull, "-o", os.DevNull)
	out, err := run(root, gcc, args...)
	if err != nil {
		return nil, fmt.Errorf("%s -v: %w\n%s", gcc, err, out)
	}
	var dirs []string
	in := false
	sc := bufio.NewScanner(bytes.NewReader(out))
	for sc.Scan() {
		l := sc.Text()
		switch {
		case strings.HasPrefix(l, "#include <...> search starts here:"):
			in = true
		case strings.HasPrefix(l, "End of search list."):
			in = false
		case in:
			d := filepath.Clean(strings.TrimSpace(l))
			if strings.Contains(d, "/lib/gcc/") || strings.Contains(d, "/c++/") {
				continue
			}
			dirs = append(dirs, d)
		}
	}
	return dirs, nil
}

// tidyArgs turns a GCC argv into a clang argv for the Xtensa target: keep the
// preprocessor view (-I/-D/-include/-std), drop codegen and GCC-only flags.
func tidyArgs(gccArgv []string, sysInc []string, file string) []string {
	out := []string{"clang", "--target=xtensa-esp-elf", "-mcpu=esp32s3", "-Wall", "-Wextra",
		"-Wno-unknown-warning-option", "-Wno-unused-parameter", "-Wno-sign-compare"}
	for i := 1; i < len(gccArgv); i++ {
		a := gccArgv[i]
		switch {
		case a == "-I" || a == "-D" || a == "-isystem" || a == "-include" || a == "-imacros":
			if i+1 < len(gccArgv) {
				out = append(out, a, gccArgv[i+1])
				i++
			}
		case strings.HasPrefix(a, "-I"), strings.HasPrefix(a, "-D"), strings.HasPrefix(a, "-isystem"),
			strings.HasPrefix(a, "-std="):
			out = append(out, a)
		case a == "-o":
			i++
		}
	}
	for _, d := range sysInc {
		out = append(out, "-isystem", d)
	}
	return append(out, "-c", file)
}

func runTidy() error {
	if err := need("clang-tidy"); err != nil {
		return err
	}
	entries, err := mainEntries()
	if err != nil {
		return err
	}
	var specs []string
	for _, a := range expandResponseFiles(entries[0].Directory, entries[0].Arguments) {
		if strings.HasPrefix(a, "-specs=") {
			specs = append(specs, a)
		}
	}
	sysInc, err := gccSysIncludes(entries[0].Arguments[0], specs)
	if err != nil {
		return err
	}

	dbDir := filepath.Join(root, "build", "lint")
	if err := os.MkdirAll(dbDir, 0o755); err != nil {
		return err
	}
	tidyDB := make([]ccEntry, len(entries))
	for i, e := range entries {
		tidyDB[i] = ccEntry{Directory: e.Directory, File: e.File, Arguments: tidyArgs(e.Arguments, sysInc, e.File)}
	}
	data, _ := json.MarshalIndent(tidyDB, "", "  ")
	if err := os.WriteFile(filepath.Join(dbDir, "compile_commands.json"), data, 0o644); err != nil {
		return err
	}

	outs, errs := parallel(entries, func(e ccEntry) ([]byte, error) {
		args := []string{"-p", dbDir, "--quiet"}
		if *fix {
			args = append(args, "--fix")
		}
		return run(root, "clang-tidy", append(args, e.File)...)
	})
	findings := 0
	for i, out := range outs {
		out = dropTidyNoise(out)
		os.Stdout.Write(out)
		findings += countDiag(out)
		if errs[i] != nil && countDiag(out) == 0 {
			return fmt.Errorf("clang-tidy %s: %v", filepath.Base(entries[i].File), errs[i])
		}
	}
	if findings > 0 {
		return fmt.Errorf("%d finding(s)", findings)
	}
	return nil
}

// dropTidyNoise removes clang-tidy's "N warnings generated." chatter.
func dropTidyNoise(out []byte) []byte {
	var b bytes.Buffer
	sc := bufio.NewScanner(bytes.NewReader(out))
	sc.Buffer(make([]byte, 1<<20), 1<<20)
	for sc.Scan() {
		l := sc.Text()
		if strings.HasSuffix(l, " generated.") || strings.HasPrefix(l, "Suppressed ") ||
			strings.HasPrefix(l, "Use -header-filter") {
			continue
		}
		b.WriteString(l)
		b.WriteByte('\n')
	}
	return b.Bytes()
}

func countDiag(out []byte) int {
	return bytes.Count(out, []byte(": warning: ")) + bytes.Count(out, []byte(": error: "))
}

// ---------------------------------------------------------------- gcc -fanalyzer

func runAnalyzer() error {
	entries, err := mainEntries()
	if err != nil {
		return err
	}
	outs, errs := parallel(entries, func(e ccEntry) ([]byte, error) {
		var argv []string
		for i := 0; i < len(e.Arguments); i++ {
			a := e.Arguments[i]
			switch {
			case a == "-o":
				argv = append(argv, "-o", os.DevNull)
				i++
			case strings.HasPrefix(a, "-fdiagnostics-color"), a == "-Werror":
			default:
				argv = append(argv, a)
			}
		}
		argv = append(argv, "-fanalyzer", "-fdiagnostics-color=never")
		return run(e.Directory, argv[0], argv[1:]...)
	})
	findings := 0
	for i, out := range outs {
		os.Stdout.Write(out)
		findings += countDiag(out)
		if errs[i] != nil && countDiag(out) == 0 {
			return fmt.Errorf("%s: %v", filepath.Base(entries[i].File), errs[i])
		}
	}
	if findings > 0 {
		return fmt.Errorf("%d finding(s)", findings)
	}
	return nil
}

// ---------------------------------------------------------------- go

func goModules() ([]string, error) {
	out, err := run(root, "go", "list", "-m", "-f", "{{.Dir}}")
	if err != nil {
		return nil, fmt.Errorf("go list -m: %v\n%s", err, out)
	}
	return strings.Fields(string(out)), nil
}

func runGo() error {
	if err := need("go"); err != nil {
		return err
	}
	mods, err := goModules()
	if err != nil {
		return err
	}
	var problems []string
	for _, m := range mods {
		rel, _ := filepath.Rel(root, m)
		gofmtArgs := []string{"-l", "."}
		if *fix {
			gofmtArgs = []string{"-l", "-w", "."}
		}
		if out, err := run(m, "gofmt", gofmtArgs...); err != nil || (len(out) > 0 && !*fix) {
			os.Stdout.Write(out)
			problems = append(problems, rel+": gofmt")
		}
		if out, err := run(m, "go", "vet", "./..."); err != nil {
			os.Stdout.Write(out)
			problems = append(problems, rel+": go vet")
		}
		if need("staticcheck") != nil {
			fmt.Println("skip staticcheck (not on PATH)")
		} else if out, err := run(m, "staticcheck", "./..."); err != nil {
			os.Stdout.Write(out)
			problems = append(problems, rel+": staticcheck")
		}
	}
	if len(problems) > 0 {
		return errors.New(strings.Join(problems, ", "))
	}
	return nil
}

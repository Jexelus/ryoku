package main

import (
	"context"
	"fmt"
	"io"
	"math"
	"net/url"
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"strings"
	"sync"
	"syscall"
	"time"
)

const webDaemon = "ryogami-web"

type webSpec struct {
	output  string
	weID    string
	itemDir string
	url     string
	fit     string
	args    []string
	props   string
	paused  bool
}

type webProc struct {
	cmd       *exec.Cmd
	stdin     io.WriteCloser
	out       chan string
	closeOnce sync.Once
	output    string
	weID      string
	itemDir   string
	url       string
	fit       string
	argsKey   string
	props     string
	gen       int64
}

func (p *webProc) startWriter() {
	p.out = make(chan string, 64)
	go func() {
		defer p.stdin.Close()
		for line := range p.out {
			if _, err := io.WriteString(p.stdin, line+"\n"); err != nil {
				return
			}
		}
	}()
}

func (p *webProc) enqueue(line string, wait bool) bool {
	if p.out == nil {
		return false
	}
	if wait {
		timer := time.NewTimer(500 * time.Millisecond)
		defer timer.Stop()
		select {
		case p.out <- line:
			return true
		case <-timer.C:
			return false
		}
	}
	select {
	case p.out <- line:
		return true
	default:
		return false
	}
}

func (p *webProc) closeInput() {
	p.closeOnce.Do(func() {
		if p.out != nil {
			close(p.out)
		} else if p.stdin != nil {
			_ = p.stdin.Close()
		}
	})
}

// webManager drives one ryogami-web WebKitGTK layer-shell process per output.
type webManager struct {
	mu          sync.Mutex
	gen         int64
	procs       map[string]*webProc
	slotGen     map[string]int64
	deaths      map[string]int
	deathAt     map[string]time.Time
	paused      bool
	bin         string
	log         *os.File
	audioCancel context.CancelFunc
}

func newWebManager() *webManager {
	return &webManager{
		procs:   map[string]*webProc{},
		slotGen: map[string]int64{},
		deaths:  map[string]int{},
		deathAt: map[string]time.Time{},
		bin:     webBinary(),
	}
}

func webBinary() string {
	if p := os.Getenv("RYOGAMI_WEB_BIN"); p != "" {
		return p
	}
	if p, err := exec.LookPath(webDaemon); err == nil {
		return p
	}
	if exe, err := os.Executable(); err == nil {
		if p := filepath.Join(filepath.Dir(exe), webDaemon); fileExists(p) {
			return p
		}
	}
	return webDaemon
}

func (w *webManager) logPath() string {
	return managedLogPath("web")
}

// outputLaunchInfo converts the compositor's physical output rect into GDK's
// logical monitor rect, carries the physical/logical scale so the page's
// devicePixelRatio can match the output instead of GTK's rounded integer scale,
// and carries the EDID model for exact monitor selection.
func outputLaunchInfo(name string) (x, y, width, height int, scale float64, model string) {
	for _, o := range outputs.list() {
		if o.Name != name {
			continue
		}
		scale = o.Scale
		if scale <= 0 {
			scale = 1
		}
		w := int(math.Round(float64(o.Width) / scale))
		h := int(math.Round(float64(o.Height) / scale))
		if w <= 0 || h <= 0 {
			w, h = o.Width, o.Height
		}
		return o.X, o.Y, w, h, scale, o.Model
	}
	return -1, -1, -1, -1, 0, ""
}

func webURL(itemDir, file string) (string, error) {
	joined, ok := safeItemJoin(itemDir, file)
	if !ok || !fileExists(joined) {
		return "", fmt.Errorf("web entry file is missing or unsafe")
	}
	u := url.URL{Scheme: "file", Path: joined}
	return u.String(), nil
}

func (m *webManager) targets(outputs []string) []string {
	if len(outputs) == 0 || contains(outputs, "*") {
		return liveSlots()
	}
	return append([]string(nil), outputs...)
}

func (m *webManager) launchArgs(spec webSpec) []string {
	x, y, width, height, scale, model := outputLaunchInfo(spec.output)
	args := []string{"--url", spec.url, "--output", spec.output, "--fit", spec.fit}
	if x >= 0 && y >= 0 {
		args = append(args, "--x", fmt.Sprint(x), "--y", fmt.Sprint(y))
	}
	if width > 0 && height > 0 {
		args = append(args, "--width", fmt.Sprint(width), "--height", fmt.Sprint(height))
	}
	if scale > 0 {
		args = append(args, "--scale", strconv.FormatFloat(scale, 'f', -1, 64))
	}
	if model != "" {
		args = append(args, "--model", model)
	}
	return args
}

func argsKey(args []string) string { return strings.Join(args, "\x00") }

func (m *webManager) spawnLocked(spec webSpec, gen int64) *webProc {
	args := m.launchArgs(spec)
	cmd := exec.Command(m.bin, args...)
	cmd.SysProcAttr = &syscall.SysProcAttr{Setpgid: true, Pdeathsig: syscall.SIGTERM}
	logPath := m.logPath()
	var logFile *os.File
	if logPath != "" {
		if f, err := os.OpenFile(logPath, os.O_CREATE|os.O_WRONLY|os.O_APPEND, 0o644); err == nil {
			cmd.Stdout = f
			cmd.Stderr = f
			logFile = f
		}
	}
	stdin, err := cmd.StdinPipe()
	if err != nil {
		if logFile != nil {
			_ = logFile.Close()
		}
		fmt.Fprintf(os.Stderr, "ryogami: %s stdin on %q: %v\n", webDaemon, spec.output, err)
		return nil
	}
	if err := cmd.Start(); err != nil {
		if logFile != nil {
			_ = logFile.Close()
		}
		fmt.Fprintf(os.Stderr, "ryogami: launch %s on %q: %v\n", webDaemon, spec.output, err)
		return nil
	}
	if logFile != nil {
		_ = logFile.Close()
	}
	props := spec.props
	if strings.TrimSpace(props) == "" {
		props = `{"properties":{},"general":{}}`
	}
	proc := &webProc{
		cmd:     cmd,
		stdin:   stdin,
		output:  spec.output,
		weID:    spec.weID,
		itemDir: spec.itemDir,
		url:     spec.url,
		fit:     spec.fit,
		argsKey: argsKey(args),
		props:   props,
		gen:     gen,
	}
	proc.startWriter()
	proc.enqueue("P"+props, false)
	if m.paused {
		_ = syscall.Kill(-cmd.Process.Pid, syscall.SIGSTOP)
	}
	go m.watch(proc, spec)
	return proc
}

func (m *webManager) watch(proc *webProc, spec webSpec) {
	err := proc.cmd.Wait()
	m.mu.Lock()
	tracked := m.procs[proc.output] == proc
	if tracked {
		delete(m.procs, proc.output)
	}
	if len(m.procs) == 0 {
		m.stopAudioLocked()
	}
	m.mu.Unlock()
	proc.closeInput()
	if !tracked {
		return
	}
	fmt.Fprintf(os.Stderr, "ryogami: %s on %q exited unexpectedly: %v\n", webDaemon, proc.output, err)
	m.respawn(proc.output, spec, proc.gen)
}

func (m *webManager) respawn(output string, spec webSpec, gen int64) {
	m.mu.Lock()
	now := time.Now()
	if now.Sub(m.deathAt[output]) > time.Minute {
		m.deaths[output] = 0
	}
	m.deaths[output]++
	m.deathAt[output] = now
	n := m.deaths[output]
	m.mu.Unlock()
	if n > 5 {
		fmt.Fprintf(os.Stderr, "ryogami: %s on %q keeps dying; leaving the preview still\n", webDaemon, output)
		return
	}
	delay := time.Second << (n - 1)
	if delay > 8*time.Second {
		delay = 8 * time.Second
	}
	time.Sleep(delay)
	m.mu.Lock()
	defer m.mu.Unlock()
	if m.slotGen[output] != gen {
		return
	}
	if _, ok := m.procs[output]; ok {
		return
	}
	if proc := m.spawnLocked(spec, gen); proc != nil {
		m.procs[output] = proc
		m.ensureAudioLocked()
	}
}

// Show starts or updates web wallpaper processes for the addressed outputs.
func (m *webManager) Show(weID, itemDir, pageURL string, outputs []string, propsJSON, fit string) error {
	targets := m.targets(outputs)
	if len(targets) == 0 {
		return nil
	}
	m.mu.Lock()
	defer m.mu.Unlock()
	if strings.TrimSpace(propsJSON) == "" {
		propsJSON = `{"properties":{},"general":{}}`
	}
	m.gen++
	gen := m.gen
	for _, output := range targets {
		spec := webSpec{
			output:  output,
			weID:    weID,
			itemDir: itemDir,
			url:     pageURL,
			fit:     fit,
			props:   propsJSON,
		}
		args := m.launchArgs(spec)
		key := argsKey(args)
		delete(m.deaths, output)
		delete(m.deathAt, output)
		if existing := m.procs[output]; existing != nil &&
			existing.weID == weID && existing.itemDir == itemDir &&
			existing.fit == fit && existing.argsKey == key {
			if existing.enqueue("P"+propsJSON, true) {
				existing.props = propsJSON
				m.slotGen[output] = gen
				existing.gen = gen
				continue
			}
			m.killProcLocked(existing)
			delete(m.procs, output)
		} else if existing != nil {
			m.killProcLocked(existing)
			delete(m.procs, output)
		}
		m.slotGen[output] = gen
		proc := m.spawnLocked(spec, gen)
		if proc == nil {
			return fmt.Errorf("%s could not start for output %s", webDaemon, output)
		}
		m.procs[output] = proc
	}
	if len(m.procs) > 0 {
		m.ensureAudioLocked()
	}
	return nil
}

func (m *webManager) killProcLocked(proc *webProc) {
	proc.closeInput()
	if proc.cmd != nil && proc.cmd.Process != nil {
		_ = syscall.Kill(-proc.cmd.Process.Pid, syscall.SIGKILL)
	}
}

// StopOutputs tears down web hosts on the named outputs (empty or "*" means all).
func (m *webManager) StopOutputs(want []string) {
	all := len(want) == 0 || contains(want, "*")
	m.mu.Lock()
	m.gen++
	gen := m.gen
	if all {
		for k, p := range m.procs {
			m.killProcLocked(p)
			delete(m.procs, k)
		}
		m.slotGen = map[string]int64{}
		m.stopAudioLocked()
		m.mu.Unlock()
		m.reapOrphans()
		return
	}
	for _, output := range want {
		m.slotGen[output] = gen
		if p := m.procs[output]; p != nil {
			m.killProcLocked(p)
			delete(m.procs, output)
		}
	}
	if len(m.procs) == 0 {
		m.stopAudioLocked()
	}
	m.mu.Unlock()
}

func (m *webManager) reapOrphans() {
	_ = exec.Command("pkill", "-x", webDaemon).Run()
}

// Stop kills every helper and any orphan from an earlier daemon instance.
func (m *webManager) Stop() {
	m.mu.Lock()
	m.gen++
	for k, p := range m.procs {
		m.killProcLocked(p)
		delete(m.procs, k)
	}
	m.slotGen = map[string]int64{}
	m.stopAudioLocked()
	m.mu.Unlock()
	m.reapOrphans()
}

// Pause halts helper process groups in place, matching the video player.
func (m *webManager) Pause(paused bool) {
	sig := syscall.SIGCONT
	if paused {
		sig = syscall.SIGSTOP
	}
	m.mu.Lock()
	defer m.mu.Unlock()
	if m.paused == paused {
		return
	}
	m.paused = paused
	for _, p := range m.procs {
		if p.cmd != nil && p.cmd.Process != nil {
			_ = syscall.Kill(-p.cmd.Process.Pid, sig)
		}
	}
}

// Playing reports whether any web host is tracked.
func (m *webManager) Playing() bool {
	m.mu.Lock()
	defer m.mu.Unlock()
	return len(m.procs) > 0
}

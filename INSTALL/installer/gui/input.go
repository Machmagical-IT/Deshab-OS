// INSTALL/installer/gui/input.go —— evdev 键盘 / 鼠标输入
//
// 不依赖 X/Wayland：直接读 /dev/input/event*。设备可以晚于安装器出现
// （NVMe/USB 异步探测），因此扫描是周期性的；读失败就关掉等下一轮重扫。
package main

import (
	"encoding/binary"
	"os"
	"path/filepath"
	"sort"
	"sync"
	"time"
)

type eventKind int

const (
	evKey eventKind = iota
	evMouseMove
	evMouseButton
	evWheel
)

// Event 是安装器 UI 唯一消费的输入事件。
type Event struct {
	Kind  eventKind
	Rune  rune
	Code  uint16
	Down  bool
	DX    int
	DY    int
	Wheel int
}

// Input 维护一组打开的 evdev 节点，把原始事件翻译成 Event。
type Input struct {
	Events chan Event

	mu      sync.Mutex
	opened  map[string]bool
	devices int
	shift   bool
	stopped bool
}

func NewInput() *Input {
	in := &Input{
		Events: make(chan Event, 256),
		opened: make(map[string]bool),
	}
	go in.scanLoop()
	return in
}

// DeviceCount 返回当前打开的输入设备数量（用于"没有输入设备"的判定）。
func (in *Input) DeviceCount() int {
	in.mu.Lock()
	defer in.mu.Unlock()
	return in.devices
}

func (in *Input) scanLoop() {
	for {
		in.mu.Lock()
		stopped := in.stopped
		in.mu.Unlock()
		if stopped {
			return
		}
		in.scan()
		time.Sleep(time.Second)
	}
}

func (in *Input) scan() {
	paths, _ := filepath.Glob("/dev/input/event*")
	sort.Strings(paths)
	for _, p := range paths {
		in.mu.Lock()
		already := in.opened[p]
		in.mu.Unlock()
		if already {
			continue
		}
		f, err := os.OpenFile(p, os.O_RDONLY, 0)
		if err != nil {
			continue
		}
		in.mu.Lock()
		in.opened[p] = true
		in.devices++
		count := in.devices
		in.mu.Unlock()
		logf("输入设备已打开 %s count=%d", p, count)
		go in.readLoop(p, f)
	}
}

func (in *Input) readLoop(path string, f *os.File) {
	defer func() {
		f.Close()
		in.mu.Lock()
		if in.opened[path] {
			delete(in.opened, path)
			in.devices--
		}
		in.mu.Unlock()
	}()

	buf := make([]byte, 24*64)
	for {
		n, err := f.Read(buf)
		if err != nil || n <= 0 {
			return
		}
		for off := 0; off+24 <= n; off += 24 {
			typ := binary.LittleEndian.Uint16(buf[off+16:])
			code := binary.LittleEndian.Uint16(buf[off+18:])
			val := int32(binary.LittleEndian.Uint32(buf[off+20:]))
			in.handle(typ, code, val)
		}
	}
}

func (in *Input) handle(typ, code uint16, val int32) {
	switch typ {
	case 1: // EV_KEY
		in.handleKey(code, val)
	case 2: // EV_REL
		switch code {
		case 0: // REL_X
			in.emit(Event{Kind: evMouseMove, DX: int(val)})
		case 1: // REL_Y
			in.emit(Event{Kind: evMouseMove, DY: int(val)})
		case 8: // REL_WHEEL
			in.emit(Event{Kind: evWheel, Wheel: int(val)})
		}
	}
}

func (in *Input) handleKey(code uint16, val int32) {
	if code == 42 || code == 54 { // LEFTSHIFT / RIGHTSHIFT
		in.mu.Lock()
		in.shift = val != 0
		in.mu.Unlock()
		return
	}
	if code == 0x110 { // BTN_LEFT
		in.emit(Event{Kind: evMouseButton, Down: val == 1})
		return
	}
	down := val == 1 || val == 2
	if val == 0 {
		down = false
	}
	if code == 28 || code == 1 || code == 103 || code == 108 {
		logf("输入按键 code=%d value=%d down=%v", code, val, down)
	}
	r, isRune := keyRune(code, in.shiftNow())
	in.emit(Event{Kind: evKey, Code: code, Down: down, Rune: r})
	_ = isRune
}

func (in *Input) shiftNow() bool {
	in.mu.Lock()
	defer in.mu.Unlock()
	return in.shift
}

func (in *Input) emit(e Event) {
	select {
	case in.Events <- e:
	default:
		// UI 来不及消费时丢事件，不能阻塞输入读取
	}
}

// keyRune 把 Linux 键码映射成字符；非字符键返回 0。
func keyRune(code uint16, shift bool) (rune, bool) {
	if r, ok := keyBase[code]; ok {
		if shift {
			if s, ok := keyShift[code]; ok {
				return s, true
			}
			if r >= 'a' && r <= 'z' {
				return r - 'a' + 'A', true
			}
		}
		return r, true
	}
	return 0, false
}

var keyBase = map[uint16]rune{
	2: '1', 3: '2', 4: '3', 5: '4', 6: '5', 7: '6', 8: '7', 9: '8', 10: '9', 11: '0',
	12: '-', 13: '=', 16: 'q', 17: 'w', 18: 'e', 19: 'r', 20: 't', 21: 'y', 22: 'u',
	23: 'i', 24: 'o', 25: 'p', 26: '[', 27: ']', 30: 'a', 31: 's', 32: 'd', 33: 'f',
	34: 'g', 35: 'h', 36: 'j', 37: 'k', 38: 'l', 39: ';', 40: '\'', 41: '`', 43: '\\',
	44: 'z', 45: 'x', 46: 'c', 47: 'v', 48: 'b', 49: 'n', 50: 'm', 51: ',', 52: '.',
	53: '/', 57: ' ',
}

var keyShift = map[uint16]rune{
	2: '!', 3: '@', 4: '#', 5: '$', 6: '%', 7: '^', 8: '&', 9: '*', 10: '(', 11: ')',
	12: '_', 13: '+', 26: '{', 27: '}', 39: ':', 40: '"', 41: '~', 43: '|', 51: '<',
	52: '>', 53: '?',
}

// 常用控制键码，供 UI 判定
const (
	keyEsc       = 1
	keyBackspace = 14
	keyTab       = 15
	keyEnter     = 28
	keySpace     = 57
	keyHome      = 102
	keyUp        = 103
	keyPageUp    = 104
	keyLeft      = 105
	keyRight     = 106
	keyEnd       = 107
	keyDown      = 108
	keyPageDown  = 109
	keyDelete    = 111
)

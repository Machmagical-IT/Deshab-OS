// INSTALL/installer/gui/fb.go —— Linux framebuffer 打开 / 软件绘制 / 提交
//
// 只依赖内核 fbdev：UEFI 下用 efifb，BIOS 下用 vesafb。
// 离屏缓冲统一为 0xAARRGGBB（忽略 alpha），Present 时按硬件通道位域转换。
package main

import (
	"encoding/binary"
	"fmt"
	"os"
	"syscall"
	"unsafe"
)

const (
	fbioGetVScreenInfo = 0x4600
	fbioGetFScreenInfo = 0x4602
	kdSetMode          = 0x4B3A
	kdGraphics         = 0x0001
	kdText             = 0x0000
)

// FB 是一块已 mmap 的 framebuffer + 一块同尺寸离屏缓冲。
type FB struct {
	file  *os.File
	tty   *os.File
	mem   []byte
	W, H  int
	pitch int
	bpp   int

	rOff, gOff, bOff uint8
	rLen, gLen, bLen uint8

	buf []uint32
}

func ioctlPtr(fd uintptr, req uintptr, ptr unsafe.Pointer) error {
	_, _, e := syscall.Syscall(syscall.SYS_IOCTL, fd, req, uintptr(ptr))
	if e != 0 {
		return e
	}
	return nil
}

func ioctlVal(fd uintptr, req uintptr, val uintptr) error {
	_, _, e := syscall.Syscall(syscall.SYS_IOCTL, fd, req, val)
	if e != 0 {
		return e
	}
	return nil
}

// OpenFB 打开 /dev/fb0 并 mmap。任何失败都返回错误，由调用方决定回退到文本安装器。
func OpenFB() (*FB, error) {
	f, err := os.OpenFile("/dev/fb0", os.O_RDWR, 0)
	if err != nil {
		return nil, fmt.Errorf("打开 /dev/fb0: %w", err)
	}

	var vi [160]byte
	if err := ioctlPtr(f.Fd(), fbioGetVScreenInfo, unsafe.Pointer(&vi[0])); err != nil {
		f.Close()
		return nil, fmt.Errorf("FBIOGET_VSCREENINFO: %w", err)
	}
	xres := int(binary.LittleEndian.Uint32(vi[0:]))
	yres := int(binary.LittleEndian.Uint32(vi[4:]))
	bpp := int(binary.LittleEndian.Uint32(vi[24:]))
	if xres <= 0 || yres <= 0 || xres > 16384 || yres > 16384 {
		f.Close()
		return nil, fmt.Errorf("framebuffer 分辨率异常: %dx%d", xres, yres)
	}
	if bpp != 16 && bpp != 24 && bpp != 32 {
		f.Close()
		return nil, fmt.Errorf("不支持的色深: %d bpp", bpp)
	}

	var fi [160]byte
	if err := ioctlPtr(f.Fd(), fbioGetFScreenInfo, unsafe.Pointer(&fi[0])); err != nil {
		f.Close()
		return nil, fmt.Errorf("FBIOGET_FSCREENINFO: %w", err)
	}
	pitch := int(binary.LittleEndian.Uint32(fi[48:]))
	if pitch <= 0 {
		pitch = xres * bpp / 8
	}
	need := pitch * yres
	if need <= 0 {
		f.Close()
		return nil, fmt.Errorf("framebuffer 尺寸为 0")
	}
	mem, err := syscall.Mmap(int(f.Fd()), 0, need, syscall.PROT_READ|syscall.PROT_WRITE, syscall.MAP_SHARED)
	if err != nil {
		f.Close()
		return nil, fmt.Errorf("mmap framebuffer: %w", err)
	}

	fb := &FB{file: f, mem: mem, W: xres, H: yres, pitch: pitch, bpp: bpp}
	fb.rOff, fb.rLen = vi[32], vi[36]
	fb.gOff, fb.gLen = vi[44], vi[48]
	fb.bOff, fb.bLen = vi[56], vi[60]
	if fb.rLen == 0 || fb.gLen == 0 || fb.bLen == 0 {
		// 驱动没填位域时按常见布局兜底（仅影响显示，不影响安装）
		if bpp == 16 {
			fb.rOff, fb.rLen = 11, 5
			fb.gOff, fb.gLen = 5, 6
			fb.bOff, fb.bLen = 0, 5
		} else {
			fb.rOff, fb.rLen = 16, 8
			fb.gOff, fb.gLen = 8, 8
			fb.bOff, fb.bLen = 0, 8
		}
	}
	fb.buf = make([]uint32, xres*yres)
	return fb, nil
}

// EnterGraphics 让 VT 进入图形模式，避免 fbcon 覆盖我们画的画面。
func (f *FB) EnterGraphics() {
	tty, err := os.OpenFile("/dev/tty0", os.O_RDWR, 0)
	if err != nil {
		return
	}
	if err := ioctlVal(tty.Fd(), kdSetMode, kdGraphics); err != nil {
		tty.Close()
		return
	}
	f.tty = tty
}

// LeaveGraphics 恢复文本模式（仅退出路径使用）。
func (f *FB) LeaveGraphics() {
	if f.tty == nil {
		return
	}
	_ = ioctlVal(f.tty.Fd(), kdSetMode, kdText)
	f.tty.Close()
	f.tty = nil
}

func (f *FB) Close() {
	f.LeaveGraphics()
	if f.mem != nil {
		_ = syscall.Munmap(f.mem)
		f.mem = nil
	}
	if f.file != nil {
		f.file.Close()
	}
}

// Clamp 把坐标钳位到屏幕内。
func (f *FB) Clamp(x, y int) (int, int) {
	if x < 0 {
		x = 0
	}
	if y < 0 {
		y = 0
	}
	if x >= f.W {
		x = f.W - 1
	}
	if y >= f.H {
		y = f.H - 1
	}
	return x, y
}

// Fill 在离屏缓冲上填充矩形。
func (f *FB) Fill(x, y, w, h int, c uint32) {
	if w <= 0 || h <= 0 {
		return
	}
	x0, y0 := x, y
	x1, y1 := x+w, y+h
	if x0 < 0 {
		x0 = 0
	}
	if y0 < 0 {
		y0 = 0
	}
	if x1 > f.W {
		x1 = f.W
	}
	if y1 > f.H {
		y1 = f.H
	}
	for yy := y0; yy < y1; yy++ {
		row := f.buf[yy*f.W : yy*f.W+f.W]
		for xx := x0; xx < x1; xx++ {
			row[xx] = c
		}
	}
}

// SetPixel 在离屏缓冲上画一个像素（已钳位）。
func (f *FB) SetPixel(x, y int, c uint32) {
	if x < 0 || y < 0 || x >= f.W || y >= f.H {
		return
	}
	f.buf[y*f.W+x] = c
}

// Present 把离屏缓冲转换成硬件像素格式并写入 framebuffer。
func (f *FB) Present() {
	w, h := f.W, f.H
	switch f.bpp {
	case 32:
		dst := unsafe.Slice((*uint32)(unsafe.Pointer(&f.mem[0])), len(f.mem)/4)
		stride := f.pitch / 4
		for y := 0; y < h; y++ {
			src := f.buf[y*w : (y+1)*w]
			row := dst[y*stride : y*stride+w]
			for x, p := range src {
				r := (p >> 16) & 0xff
				g := (p >> 8) & 0xff
				b := p & 0xff
				row[x] = r<<f.rOff | g<<f.gOff | b<<f.bOff
			}
		}
	case 16:
		dst := unsafe.Slice((*uint16)(unsafe.Pointer(&f.mem[0])), len(f.mem)/2)
		stride := f.pitch / 2
		for y := 0; y < h; y++ {
			src := f.buf[y*w : (y+1)*w]
			row := dst[y*stride : y*stride+w]
			for x, p := range src {
				r := (p >> 16) & 0xff
				g := (p >> 8) & 0xff
				b := p & 0xff
				rv := r >> (8 - f.rLen)
				gv := g >> (8 - f.gLen)
				bv := b >> (8 - f.bLen)
				row[x] = uint16(rv<<f.rOff | gv<<f.gOff | bv<<f.bOff)
			}
		}
	case 24:
		stride := f.pitch
		for y := 0; y < h; y++ {
			src := f.buf[y*w : (y+1)*w]
			row := f.mem[y*stride:]
			for x, p := range src {
				r := uint8((p >> 16) & 0xff)
				g := uint8((p >> 8) & 0xff)
				b := uint8(p & 0xff)
				row[x*3+int(f.rOff)/8] = r
				row[x*3+int(f.gOff)/8] = g
				row[x*3+int(f.bOff)/8] = b
			}
		}
	}
}

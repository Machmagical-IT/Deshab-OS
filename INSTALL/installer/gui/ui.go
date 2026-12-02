// INSTALL/installer/gui/ui.go —— 绘制基元、配色、按钮与进度条
package main

import "fmt"

type Rect struct{ X, Y, W, H int }

func (r Rect) In(x, y int) bool {
	return x >= r.X && y >= r.Y && x < r.X+r.W && y < r.Y+r.H
}

func (r Rect) Right() int  { return r.X + r.W }
func (r Rect) Bottom() int { return r.Y + r.H }

// 配色：深蓝夜景 + 青色强调，与 Deshab 启动画面同一语言。
const (
	colBGTop      uint32 = 0xFF081420
	colBGBottom   uint32 = 0xFF16324A
	colCard       uint32 = 0xFF0F1F2E
	colCardBorder uint32 = 0xFF22455F
	colText       uint32 = 0xFFE7F2F9
	colDim        uint32 = 0xFF8FA8BC
	colAccent     uint32 = 0xFF4FC3F7
	colAccentDim  uint32 = 0xFF1D4E68
	colOk         uint32 = 0xFF46C46A
	colWarn       uint32 = 0xFFE3A53C
	colDanger     uint32 = 0xFFE2554B
	colButton     uint32 = 0xFF1B344A
	colButtonHot  uint32 = 0xFF27526F
	colPrimary    uint32 = 0xFF2E8BC0
	colPrimaryHot uint32 = 0xFF3AA3DC
	colSelected   uint32 = 0xFF1E4863
	colInputBG    uint32 = 0xFF0A1824
)

type buttonHit struct {
	r  Rect
	id string
}

// App 持有全部界面状态；流程逻辑在 flow.go。
type App struct {
	fb  *FB
	in  *Input
	cfg Config
	ch  chan any

	screen screen
	frame  int
	dirty  bool
	quit   bool
	now    int64

	mouseX, mouseY int
	mouseDown      bool
	buttons        []buttonHit

	srcBusy bool
	srcErr  string
	srcs    []SrcFile
	srcSel  int

	disks      []Disk
	diskSel    int
	diskScan   int
	diskWarn   string
	confirmBuf string
	confirmBad bool

	inst      InstallProgress
	instSpeed int64
	lastProg  InstallProgress
	lastTime  int64

	doneCount    int
	doneDeadline int64
	errCode      string
	errMsg       string
	errRetry     func()

	noInputSince int64
}

func NewApp(fb *FB, in *Input, cfg Config) *App {
	return &App{
		fb:      fb,
		in:      in,
		cfg:     cfg,
		ch:      make(chan any, 64),
		screen:  scBoot,
		srcBusy: true,
		dirty:   true,
		now:     nowMS(),
	}
}

// needBytes 是目标磁盘的最低容量：不能小于所选镜像文件。
func (a *App) needBytes() int64 {
	if a.srcSel >= 0 && a.srcSel < len(a.srcs) {
		return a.srcs[a.srcSel].Size
	}
	return 0
}

// ---------- 基元 ----------

func (a *App) fill(r Rect, c uint32) { a.fb.Fill(r.X, r.Y, r.W, r.H, c) }

func (a *App) roundRect(r Rect, rad int, c uint32) {
	if rad*2 > r.W {
		rad = r.W / 2
	}
	if rad*2 > r.H {
		rad = r.H / 2
	}
	if rad <= 0 {
		a.fill(r, c)
		return
	}
	a.fill(Rect{r.X + rad, r.Y, r.W - 2*rad, r.H}, c)
	a.fill(Rect{r.X, r.Y + rad, rad, r.H - 2*rad}, c)
	a.fill(Rect{r.X + r.W - rad, r.Y + rad, rad, r.H - 2*rad}, c)
	rr := rad * rad
	for dy := 0; dy < rad; dy++ {
		for dx := 0; dx < rad; dx++ {
			ox, oy := dx-rad, dy-rad
			if ox*ox+oy*oy > rr {
				continue
			}
			a.fb.SetPixel(r.X+dx, r.Y+dy, c)
			a.fb.SetPixel(r.X+r.W-1-dx, r.Y+dy, c)
			a.fb.SetPixel(r.X+dx, r.Y+r.H-1-dy, c)
			a.fb.SetPixel(r.X+r.W-1-dx, r.Y+r.H-1-dy, c)
		}
	}
}

func (a *App) panel(r Rect) {
	a.roundRect(Rect{r.X - 1, r.Y - 1, r.W + 2, r.H + 2}, 12, colCardBorder)
	a.roundRect(r, 11, colCard)
}

func (a *App) background() {
	w, h := a.fb.W, a.fb.H
	for y := 0; y < h; y++ {
		t := uint32(y) * 255 / uint32(h)
		c := lerpColor(colBGTop, colBGBottom, t)
		a.fb.Fill(0, y, w, 1, c)
	}
}

func lerpColor(c0, c1 uint32, t uint32) uint32 {
	r0, g0, b0 := (c0>>16)&0xff, (c0>>8)&0xff, c0&0xff
	r1, g1, b1 := (c1>>16)&0xff, (c1>>8)&0xff, c1&0xff
	r := r0 + (r1-r0)*t/255
	g := g0 + (g1-g0)*t/255
	b := b0 + (b1-b0)*t/255
	return 0xFF000000 | r<<16 | g<<8 | b
}

// text 在 (x,y) 画一行文本；返回结束 x。
func (a *App) text(x, y int, s string, c uint32, scale int) int {
	return a.DrawText(x, y, s, c, scale)
}

func (a *App) textCenter(r Rect, s string, c uint32, scale int) {
	tw := TextWidth(s, scale)
	th := 16 * scale
	a.text(r.X+(r.W-tw)/2, r.Y+(r.H-th)/2, s, c, scale)
}

// button 画按钮并登记点击区域。
func (a *App) button(r Rect, label, id string, primary, enabled bool) {
	hover := r.In(a.mouseX, a.mouseY) && enabled
	base := colButton
	if primary {
		base = colPrimary
		if hover {
			base = colPrimaryHot
		}
	} else if hover {
		base = colButtonHot
	}
	fg := colText
	if !enabled {
		base = 0xFF17222C
		fg = 0xFF546A7A
	}
	a.roundRect(r, 8, base)
	a.textCenter(r, label, fg, 1)
	if enabled {
		a.buttons = append(a.buttons, buttonHit{r: r, id: id})
	}
}

func (a *App) progressBar(r Rect, pct float64, color uint32) {
	if pct < 0 {
		pct = 0
	}
	if pct > 1 {
		pct = 1
	}
	a.roundRect(r, r.H/2, colInputBG)
	fw := int(float64(r.W) * pct)
	if fw > 2 {
		a.roundRect(Rect{r.X, r.Y, fw, r.H}, r.H/2, color)
	}
}

func (a *App) spinner(x, y int, color uint32) {
	const n = 8
	pos := a.frame % n
	for i := 0; i < n; i++ {
		cx := x + 0
		cy := y + 0
		var dx, dy int
		switch i {
		case 0:
			dy = -8
		case 1:
			dx, dy = 6, -6
		case 2:
			dx = 8
		case 3:
			dx, dy = 6, 6
		case 4:
			dy = 8
		case 5:
			dx, dy = -6, 6
		case 6:
			dx = -8
		case 7:
			dx, dy = -6, -6
		}
		col := color
		if (i+pos)%n >= n/2 {
			col = colAccentDim
		}
		a.fb.Fill(cx+dx-1, cy+dy-1, 3, 3, col)
	}
}

func (a *App) cursor() {
	x, y := a.mouseX, a.mouseY
	if x == 0 && y == 0 {
		return
	}
	// 黑色描边 + 白色箭头
	for dy := 0; dy < 17; dy++ {
		for dx := 0; dx < 12; dx++ {
			if !cursorShape(dx, dy) {
				continue
			}
			a.fb.SetPixel(x+dx-1, y+dy-1, 0xFF000000)
			a.fb.SetPixel(x+dx+1, y+dy+1, 0xFF000000)
			a.fb.SetPixel(x+dx+1, y+dy-1, 0xFF000000)
			a.fb.SetPixel(x+dx-1, y+dy+1, 0xFF000000)
		}
	}
	for dy := 0; dy < 17; dy++ {
		for dx := 0; dx < 12; dx++ {
			if cursorShape(dx, dy) {
				a.fb.SetPixel(x+dx, y+dy, 0xFFFFFFFF)
			}
		}
	}
}

func cursorShape(x, y int) bool {
	if y > 16 {
		return false
	}
	if x <= 6 {
		if y >= x*2-1 && y <= x*2+2 {
			return true
		}
		if x == 0 && y <= 16 {
			return true
		}
	}
	// 尾部细柄
	if x >= 7 && x <= 10 && y >= 13 && y <= 16 {
		return true
	}
	return false
}

// ---------- 数字格式化 ----------

func fmtBytes(n int64) string {
	const unit = 1024
	if n < unit {
		return fmt.Sprintf("%d B", n)
	}
	div, exp := int64(unit), 0
	for m := n / unit; m >= unit && exp < 4; m /= unit {
		div *= unit
		exp++
	}
	v := float64(n) / float64(div)
	return fmt.Sprintf("%.1f %cB", v, "KMGT"[exp])
}

func fmtSpeed(bps int64) string {
	if bps <= 0 {
		return "-"
	}
	return fmtBytes(bps) + "/s"
}

func fmtDuration(sec int64) string {
	if sec < 0 {
		return "-"
	}
	if sec < 60 {
		return fmt.Sprintf("%d %s", sec, txtSecond)
	}
	if sec < 3600 {
		return fmt.Sprintf("%d %s %d %s", sec/60, txtMinute, sec%60, txtSecond)
	}
	return fmt.Sprintf("%d %s %d %s", sec/3600, txtHour, (sec%3600)/60, txtMinute)
}

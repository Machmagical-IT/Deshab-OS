// INSTALL/installer/gui/font.go —— 1bpp 位图字体绘制
//
// 字体数据由 tools/genfont.ps1 从 texts.go 的文案生成（ASCII 8x16 / 汉字 16x16）。
package main

// glyphRow 返回某个字符在某一行上的点阵与该字符的宽度。
func glyphRow(r rune, row int) (bits uint16, w int, ok bool) {
	if r >= 32 && r < 127 {
		return uint16(asciiGlyphs[r-32][row]), asciiCellW, true
	}
	if g, found := cjkGlyphs[r]; found {
		return g[row], cjkCellW, true
	}
	return 0, cjkCellW, false
}

// TextWidth 返回字符串按 scale 放大后的像素宽度。
func TextWidth(s string, scale int) int {
	w := 0
	for _, r := range s {
		w += runeWidth(r)
	}
	return w * scale
}

func runeWidth(r rune) int {
	if r >= 32 && r < 127 {
		return asciiCellW
	}
	return cjkCellW
}

// DrawText 在 (x,y) 处绘制文本，返回结束处的 x 坐标。
// 缺字（字体表没有的汉字）画一个空心方框，保证肉眼可见而不是静默消失。
func (a *App) DrawText(x, y int, s string, color uint32, scale int) int {
	if scale < 1 {
		scale = 1
	}
	cx := x
	for _, r := range s {
		bits, w, ok := glyphRow(r, 0)
		_ = bits
		if !ok {
			// 缺字方框
			a.drawHLine(cx+2*scale, y+3*scale, (w-4)*scale, color)
			a.drawHLine(cx+2*scale, y+13*scale, (w-4)*scale, color)
			a.drawVLine(cx+2*scale, y+3*scale, 10*scale, color)
			a.drawVLine(cx+(w-2)*scale, y+3*scale, 10*scale, color)
			cx += w * scale
			continue
		}
		for gy := 0; gy < 16; gy++ {
			bits, _, _ := glyphRow(r, gy)
			if bits == 0 {
				continue
			}
			for gx := 0; gx < w; gx++ {
				if bits&(1<<uint(w-1-gx)) == 0 {
					continue
				}
				fb := a.fb
				px := cx + gx*scale
				py := y + gy*scale
				if scale == 1 {
					fb.SetPixel(px, py, color)
					continue
				}
				fb.Fill(px, py, scale, scale, color)
			}
		}
		cx += w * scale
	}
	return cx
}

func (a *App) drawHLine(x, y, w int, c uint32) {
	a.fb.Fill(x, y, w, 1, c)
}

func (a *App) drawVLine(x, y, h int, c uint32) {
	a.fb.Fill(x, y, 1, h, c)
}

// WrapText 按像素宽度折行；支持显式换行与空格分词，汉字逐字断行。
func WrapText(s string, maxPx, scale int) []string {
	if maxPx <= 0 {
		return []string{s}
	}
	var out []string
	var line []rune
	lineW := 0
	flush := func() {
		out = append(out, string(line))
		line = line[:0]
		lineW = 0
	}
	for _, r := range s {
		if r == '\n' {
			flush()
			continue
		}
		w := runeWidth(r) * scale
		if lineW+w > maxPx && len(line) > 0 {
			flush()
			if r == ' ' {
				continue
			}
		}
		line = append(line, r)
		lineW += w
	}
	if len(line) > 0 || len(out) == 0 {
		flush()
	}
	return out
}

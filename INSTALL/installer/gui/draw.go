// INSTALL/installer/gui/draw.go —— 各屏幕绘制
package main

import "fmt"

func (a *App) card() Rect {
	w, h := a.fb.W, a.fb.H
	cw := w - 120
	if cw > 1040 {
		cw = 1040
	}
	if cw < 420 {
		cw = w - 40
	}
	ch := h - 230
	if ch > 620 {
		ch = 620
	}
	if ch < 260 {
		ch = h - 170
	}
	return Rect{X: (w - cw) / 2, Y: 150, W: cw, H: ch}
}

func (a *App) draw() {
	a.buttons = a.buttons[:0]
	a.background()
	a.drawHeader()
	c := a.card()
	switch a.screen {
	case scBoot:
		a.drawBoot(c)
	case scSource:
		a.drawSource(c)
	case scDisk:
		a.drawDisk(c)
	case scConfirm:
		a.drawConfirm(c)
	case scInstall:
		a.drawInstall(c)
	case scDone:
		a.drawDone(c)
	case scError:
		a.drawError(c)
	}
	a.textCenter(Rect{0, a.fb.H - 34, a.fb.W, 20}, txtFooter, colDim, 1)
	a.cursor()
}

func (a *App) drawHeader() {
	a.roundRect(Rect{48, 36, 40, 40}, 10, colAccentDim)
	a.text(62, 46, "D", colAccent, 1)
	a.text(102, 36, txtProduct, colText, 2)
	a.text(104, 74, txtProductSub, colDim, 1)

	steps := []string{stepSource, stepDisk, stepConfirm, stepInstall}
	cur := -1
	switch a.screen {
	case scSource:
		cur = 0
	case scDisk:
		cur = 1
	case scConfirm:
		cur = 2
	case scInstall, scDone:
		cur = 3
	}
	// 右对齐排布
	const gap = 18
	total := 0
	for i, s := range steps {
		total += TextWidth(fmt.Sprintf("%d", i+1), 1) + 4 + TextWidth(s, 1)
		if i != len(steps)-1 {
			total += gap + TextWidth("›", 1)
		}
	}
	x := a.fb.W - 48 - total
	y := 50
	for i, s := range steps {
		col := colDim
		if i < cur {
			col = colOk
		} else if i == cur {
			col = colAccent
		}
		num := fmt.Sprintf("%d", i+1)
		x = a.text(x, y, num, col, 1) + 4
		x = a.text(x, y, s, col, 1)
		if i != len(steps)-1 {
			x = a.text(x+8, y, "›", colDim, 1) + 10
		}
	}
}

func (a *App) sectionTitle(c Rect, s string, color uint32) {
	a.text(c.X+32, c.Y+28, s, color, 2)
}

func (a *App) drawBoot(c Rect) {
	a.panel(c)
	cx := c.X + c.W/2
	t := txtBootTitle
	a.text(cx-TextWidth(t, 2)/2, c.Y+c.H/2-60, t, colText, 2)
	a.spinner(cx-4, c.Y+c.H/2+20, colAccent)
	hint := txtBootHint
	a.text(cx-TextWidth(hint, 1)/2, c.Y+c.H/2+50, hint, colDim, 1)
}

func (a *App) drawSource(c Rect) {
	a.panel(c)
	a.sectionTitle(c, txtSourceTitle, colText)

	if a.srcErr != "" {
		a.text(c.X+32, c.Y+90, txtSourceFail, colDanger, 2)
		y := c.Y + 140
		for _, line := range WrapText(txtSourceFailBody, c.W-80, 1) {
			a.text(c.X+32, y, line, colText, 1)
			y += 26
		}
		a.text(c.X+32, y+10, a.srcErr, colDim, 1)
		a.button(Rect{c.Right() - 240, c.Bottom() - 66, 96, 40}, txtRetry, "retry-source", true, true)
		a.button(Rect{c.Right() - 132, c.Bottom() - 66, 96, 40}, txtQuit, "quit", false, true)
		return
	}

	if a.srcBusy {
		a.spinner(c.X+c.W/2-4, c.Y+c.H/2-40, colAccent)
		t := txtSourceBusy
		a.text(c.X+(c.W-TextWidth(t, 1))/2, c.Y+c.H/2, t, colAccent, 1)
		note := txtSrcNote
		a.text(c.X+(c.W-TextWidth(note, 1))/2, c.Y+c.H/2+30, note, colDim, 1)
		a.button(Rect{c.Right() - 132, c.Bottom() - 66, 96, 40}, txtQuit, "quit", false, true)
		return
	}

	hdrY := c.Y + 92
	a.text(c.X+44, hdrY, txtSrcName, colDim, 1)
	a.text(c.X+400, hdrY, txtSrcSize, colDim, 1)

	rowY := hdrY + 30
	rowH := 44
	maxRows := (c.Bottom() - 150 - rowY) / rowH
	if maxRows < 1 {
		maxRows = 1
	}
	if len(a.srcs) == 0 {
		a.text(c.X+44, rowY+10, txtSourceEmpty, colWarn, 1)
	} else {
		start := 0
		if a.srcSel >= maxRows {
			start = a.srcSel - maxRows + 1
		}
		for i := start; i < len(a.srcs) && i < start+maxRows; i++ {
			f := a.srcs[i]
			r := Rect{c.X + 32, rowY + (i-start)*rowH, c.W - 64, rowH - 6}
			if i == a.srcSel {
				a.roundRect(r, 8, colSelected)
				a.roundRect(Rect{r.X, r.Y, 4, r.H}, 2, colAccent)
			}
			txtY := r.Y + 13
			a.text(r.X+16, txtY, f.Name, colText, 1)
			a.text(r.X+376, txtY, fmtBytes(f.Size), colText, 1)
			a.addHit(r, fmt.Sprintf("srcsel:%d", i))
		}
	}

	a.text(c.X+32, c.Bottom()-78, txtSrcHint, colDim, 1)
	a.button(Rect{c.Right() - 132, c.Bottom() - 66, 96, 40}, txtNext, "next-src", true, len(a.srcs) > 0)
}

func (a *App) drawDisk(c Rect) {
	a.panel(c)
	a.sectionTitle(c, txtDiskTitle, colText)
	a.text(c.X+32, c.Y+76, txtDiskNeed, colDim, 1)

	hdrY := c.Y + 112
	a.text(c.X+44, hdrY, txtDiskName, colDim, 1)
	a.text(c.X+220, hdrY, txtDiskSize, colDim, 1)
	a.text(c.X+340, hdrY, txtDiskModel, colDim, 1)

	rowY := hdrY + 30
	rowH := 44
	maxRows := (c.Bottom() - 150 - rowY) / rowH
	if maxRows < 1 {
		maxRows = 1
	}
	if len(a.disks) == 0 {
		a.text(c.X+44, rowY+10, txtDiskBusy, colWarn, 1)
	} else {
		start := 0
		if a.diskSel >= maxRows {
			start = a.diskSel - maxRows + 1
		}
		for i := start; i < len(a.disks) && i < start+maxRows; i++ {
			d := a.disks[i]
			r := Rect{c.X + 32, rowY + (i-start)*rowH, c.W - 64, rowH - 6}
			if i == a.diskSel {
				a.roundRect(r, 8, colSelected)
				a.roundRect(Rect{r.X, r.Y, 4, r.H}, 2, colAccent)
			}
			txtY := r.Y + 13
			a.text(r.X+16, txtY, "/dev/"+d.Name, colText, 1)
			a.text(r.X+204, txtY, diskSizeGiB(d.Size), colText, 1)
			model := d.Model
			if d.Removable {
				model += "  (" + txtRemovable + ")"
			}
			a.text(r.X+324, txtY, model, colDim, 1)
			a.addHit(r, fmt.Sprintf("sel:%d", i))
		}
	}

	if a.diskWarn != "" {
		a.text(c.X+32, c.Bottom()-120, a.diskWarn, colDanger, 1)
	}
	// 提示行必须让开左下角的"上一步"按钮，否则长提示会和按钮重叠
	a.text(c.X+32, c.Bottom()-98, txtDiskHint, colDim, 1)
	a.button(Rect{c.X + 32, c.Bottom() - 66, 96, 40}, txtBack, "back-disk", false, true)
	a.button(Rect{c.Right() - 132, c.Bottom() - 66, 96, 40}, txtNext, "next-disk", true, len(a.disks) > 0)
}

func (a *App) drawConfirm(c Rect) {
	a.panel(c)
	a.sectionTitle(c, txtConfirmTitle, colDanger)
	y := c.Y + 84
	for _, line := range WrapText(txtConfirmBody, c.W-80, 1) {
		a.text(c.X+32, y, line, colText, 1)
		y += 26
	}

	src := "—"
	if a.srcSel >= 0 && a.srcSel < len(a.srcs) {
		f := a.srcs[a.srcSel]
		src = f.Name + "   " + fmtBytes(f.Size)
	}
	target := "—"
	if a.diskSel >= 0 && a.diskSel < len(a.disks) {
		d := a.disks[a.diskSel]
		target = "/dev/" + d.Name + "   " + diskSizeGiB(d.Size)
		if d.Model != "" {
			target += "   " + d.Model
		}
	}
	a.roundRect(Rect{c.X + 32, y + 6, c.W - 64, 126}, 8, colInputBG)
	a.text(c.X+48, y+16, txtFrom+":", colDim, 1)
	a.text(c.X+48+TextWidth(txtFrom+":", 1)+16, y+16, src, colText, 1)
	a.text(c.X+48, y+44, txtTo+":", colDim, 1)
	a.text(c.X+48+TextWidth(txtTo+":", 1)+16, y+44, target, colWarn, 1)
	if a.targetLayout != nil {
		for i, role := range []partRole{roleESP, roleData, roleWin} {
			p := a.targetLayout.Parts[role]
			line := fmt.Sprintf("%s  %s", p.Name, fmtBytes(int64(p.Sectors*512)))
			a.text(c.X+48+i*300, y+82, line, colText, 1)
		}
	}
	y += 162

	a.text(c.X+32, y, txtConfirmType, colText, 1)
	box := Rect{c.X + 32 + TextWidth(txtConfirmType, 1) + 16, y - 12, 220, 44}
	a.roundRect(box, 8, colInputBG)
	a.roundRect(Rect{box.X - 1, box.Y - 1, box.W + 2, box.H + 2}, 9, colCardBorder)
	a.text(box.X+14, box.Y+14, a.confirmBuf, colText, 1)
	if (a.frame/4)%2 == 0 {
		cx := box.X + 14 + TextWidth(a.confirmBuf, 1)
		a.fb.Fill(cx+1, box.Y+12, 2, 20, colAccent)
	}
	if a.confirmBad {
		a.text(c.X+32, y+44, txtConfirmBad, colDanger, 1)
	}

	a.button(Rect{c.Right() - 320, c.Bottom() - 66, 120, 40}, txtBack, "back-confirm", false, true)
	a.button(Rect{c.Right() - 184, c.Bottom() - 66, 148, 40}, txtConfirmGo, "install", true, true)
}

func (a *App) drawInstall(c Rect) {
	a.panel(c)
	a.sectionTitle(c, txtInstallTitle, colText)

	p := a.inst
	y := c.Y + 82
	phase := txtPhasePrep
	switch p.Phase {
	case 1:
		phase = txtPhaseCopy
	case 2:
		phase = txtPhaseVerify
	case 3:
		phase = txtPhaseDone
	}
	a.spinner(c.X+40, y+8, colAccent)
	a.text(c.X+64, y, phase, colAccent, 1)
	y += 40
	if p.Partition != "" {
		a.text(c.X+40, y, p.Partition+"  "+p.Current, colDim, 1)
		y += 30
	} else if p.Name != "" {
		label := txtSrcFile + "：" + p.Name
		a.text(c.X+40, y, label, colDim, 1)
		y += 30
	}

	// 总进度
	a.text(c.X+40, y, txtTotal+":", colDim, 1)
	bar := Rect{c.X + 40, y + 24, c.W - 80, 18}
	pct := 0.0
	if p.Total > 0 {
		pct = float64(p.Got) / float64(p.Total)
	}
	a.progressBar(bar, pct, colOk)
	a.text(bar.X, bar.Bottom()+10, fmt.Sprintf("%s / %s", fmtBytes(p.Got), fmtBytes(p.Total)), colDim, 1)
	a.text(bar.Right()-TextWidth(fmt.Sprintf("%.1f%%", pct*100), 1), bar.Bottom()+10,
		fmt.Sprintf("%.1f%%", pct*100), colDim, 1)
	y = bar.Bottom() + 48

	speed := fmt.Sprintf("%s %s", txtSpeed, fmtSpeed(a.instSpeed))
	remain := "-"
	if a.instSpeed > 0 && p.Total > p.Got {
		remain = fmtDuration((p.Total - p.Got) / a.instSpeed)
	}
	remLabel := fmt.Sprintf("%s %s", txtRemain, remain)
	wrote := fmt.Sprintf("%s %s", txtWritten, fmtBytes(p.Written))
	a.text(c.X+40, y, speed, colText, 1)
	a.text(c.X+40+220, y, remLabel, colText, 1)
	a.text(c.X+40+460, y, wrote, colText, 1)

	a.text(c.X+40, c.Bottom()-52, txtInstallNote, colWarn, 1)
}

func (a *App) drawDone(c Rect) {
	a.panel(c)
	a.sectionTitle(c, txtDoneTitle, colOk)
	y := c.Y + 100
	for _, line := range WrapText(txtDoneBody, c.W-80, 1) {
		a.text(c.X+32, y, line, colText, 1)
		y += 30
	}
	y += 10
	a.text(c.X+32, y, txtDoneRemove, colText, 1)
	y += 50
	if a.doneCount > 0 {
		a.text(c.X+32, y, fmt.Sprintf("%d %s", a.doneCount, txtDoneCount), colAccent, 1)
	}
	a.button(Rect{c.Right() - 160, c.Bottom() - 66, 124, 40}, txtPoweroffNow, "poweroff", true, true)
}

func (a *App) drawError(c Rect) {
	a.panel(c)
	a.sectionTitle(c, txtErrTitle, colDanger)
	y := c.Y + 92
	a.text(c.X+32, y, txtErrCode+": "+a.errCode, colWarn, 1)
	y += 34
	for _, line := range WrapText(a.errMsg, c.W-80, 1) {
		a.text(c.X+32, y, line, colText, 1)
		y += 26
	}
	a.text(c.X+32, c.Bottom()-78, txtErrHint, colDim, 1)
	if a.errRetry != nil {
		a.button(Rect{c.Right() - 240, c.Bottom() - 66, 96, 40}, txtRetry, "retry", true, true)
	}
	a.button(Rect{c.Right() - 132, c.Bottom() - 66, 96, 40}, txtQuit, "quit", false, true)
}

// addHit 登记一个不可见点击区域（列表行等）。
func (a *App) addHit(r Rect, id string) {
	a.buttons = append(a.buttons, buttonHit{r: r, id: id})
}

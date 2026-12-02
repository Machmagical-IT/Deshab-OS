// INSTALL/installer/gui/texts.go —— 图形安装器全部界面文案
//
// 字体生成器扫描全部 Go 源码里的非 ASCII 字符，改文案/错误信息后重跑：
//
//	powershell -File INSTALL\installer\gui\tools\genfont.ps1
package main

const (
	txtProduct    = "DeshabOS 安装器"
	txtProductSub = "DeshabOS Installer"
	txtBootTitle  = "正在准备安装环境"
	txtBootHint   = "扫描镜像磁盘并初始化图形界面…"

	stepSource  = "镜像"
	stepDisk    = "目标磁盘"
	stepConfirm = "确认"
	stepInstall = "安装"

	txtRetry = "重试"
	txtQuit  = "退出"
	txtBack  = "上一步"
	txtNext  = "下一步"

	txtSourceTitle    = "选择镜像"
	txtSourceBusy     = "正在扫描镜像磁盘…"
	txtSourceFail     = "无法枚举镜像磁盘"
	txtSourceFailBody = "没有发现可安装的镜像磁盘。请确认 ISO/run_installer.bat 已把本文件夹的 deshab-*.img 以只读磁盘接入虚拟机，然后重试。"
	txtSourceEmpty    = "没有发现 deshab-*.img 镜像磁盘。"
	txtSrcName        = "镜像"
	txtSrcSize        = "大小"
	txtSrcHint        = "↑ ↓ 选择镜像，Enter 进入下一步，Esc 退出"
	txtSrcNote        = "镜像由宿主机以只读磁盘接入，安装器直接把它复制到目标磁盘，无需联网。"

	txtDiskTitle    = "选择目标磁盘"
	txtDiskBusy     = "正在扫描磁盘…"
	txtDiskEmpty    = "未检测到可写入的磁盘。请插入 U 盘或连接硬盘后重试。"
	txtDiskNeedFmt  = "目标磁盘需要至少 %s。写入会抹除分区表与全部数据。"
	txtDiskTooSmall = "容量不足：目标磁盘不能小于镜像。"
	txtDiskName     = "名称"
	txtDiskSize     = "容量"
	txtDiskModel    = "型号"
	txtRemovable    = "可移动"
	txtDiskHint     = "↑ ↓ 选择磁盘，Enter 进入下一步，Esc 返回"

	txtConfirmTitle = "危险操作：确认写入"
	txtConfirmBody  = "以下磁盘上的分区表与全部数据将被永久删除，且无法恢复："
	txtConfirmType  = "请输入 YES 确认："
	txtConfirmGo    = "确认并开始写入"
	txtConfirmBad   = "输入不匹配，未开始安装。"
	txtFrom         = "源镜像"
	txtTo           = "目标磁盘"

	txtInstallTitle = "正在安装"
	txtPhasePrep    = "正在准备"
	txtPhaseCopy    = "正在复制镜像到磁盘"
	txtTotal        = "总计"
	txtSpeed        = "速度"
	txtRemain       = "剩余"
	txtInstallNote  = "请勿断电，请勿拔出安装介质。"
	txtWritten      = "已写入"
	txtSrcFile      = "镜像"

	txtDoneTitle   = "安装完成"
	txtDoneBody    = "DeshabOS 已成功写入目标磁盘。"
	txtDoneRemove  = "请移除安装介质，然后重启计算机。"
	txtDoneCount   = "秒后自动关机"
	txtPoweroffNow = "立即关机"

	txtErrTitle = "安装失败"
	txtErrCode  = "错误代码"
	txtErrHint  = "按 R 重试，按 Esc 关机"
	txtUnknown  = "未知错误"

	txtNoFB    = "界面初始化失败：没有可用的 framebuffer。"
	txtNoIn    = "没有检测到键盘或鼠标，无法操作图形界面。"
	txtNoInAlt = "请改用文本安装模式后重试。"

	txtSecond = "秒"
	txtMinute = "分"
	txtHour   = "小时"

	txtFooter = "DeshabOS 安装器 · ↑ ↓ 选择 · Enter 确认 · Esc 返回"
)

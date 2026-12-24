param(
    # dev/release/realtest: panic=strict; ne: panic=fallback (FUCK 可改).
    # both = dev+release, all = dev+release+ne（不再包含 realtest）。
    # Default packs the two images (dev + release). Each image is 25GiB:
    # ESP 7GiB, DATA 3GiB, WIN the remainder.
    [ValidateSet('dev','release','realtest','ne','both','all')][string]$Variant = 'both',
    [switch]$Vhd,

    # Optional Windows 11 Guest provisioning. The ISO is expanded into the
    # p3 NTFS partition (SYSTEM/WIN); no separate persistent Guest ESP/MSR.
    [switch]$WindowsGuest,
    [string]$WindowsIso,
    [ValidateRange(1, 99)][int]$WindowsEditionIndex = 4,
    [ValidateRange(32, 512)][int]$WindowsSizeGiB = 80,
    [string]$WindowsDrivers,
    [string]$WindowsGuestAgent
)

$ErrorActionPreference = 'Stop'

$Root = Split-Path -Parent $MyInvocation.MyCommand.Path
$UtsmDir = Join-Path $Root 'CODE\UTSM'
$DskDir = Join-Path $Root 'CODE\dsk'
# SYSTEM/ 下只有三个分区目录：ESP(p1 FAT32) / DATA(p2 ext4) / WIN(p3 NTFS)。
# 一个目录 = 一个分区，打包器原样拷贝，不再按白名单重新分类。
# 跨分区重复内容写在 SYSTEM/LINKS.CNF（见 CODE/linux/pack_system_image.sh）。
$SystemDir = Join-Path $Root 'SYSTEM'
$EspDir = Join-Path $SystemDir 'ESP'
$DataDir = Join-Path $SystemDir 'DATA'
$WinDir = Join-Path $SystemDir 'WIN'
$IsoDir = Join-Path $Root 'ISO'
$ConfigsDir = Join-Path $Root 'build\configs'
$Output = Join-Path $EspDir 'boot\utsm.elf'
$DskOutput = Join-Path $EspDir 'system\deshab64\deshab.elf'
$DevImagePath = Join-Path $IsoDir 'deshab-dev.img'
$ReleaseImagePath = Join-Path $IsoDir 'deshab-release.img'
$RealtestImagePath = Join-Path $IsoDir 'deshab-realtest.img'
$NeImagePath = Join-Path $IsoDir 'deshab-ne.img'
$BuildTmp = Join-Path $Root '.build_tmp'
$WindowsWorkDir = Join-Path $BuildTmp 'windows'
$WindowsPayloadDir = Join-Path $SystemDir 'windows'
$WindowsPreparedWim = Join-Path $WindowsPayloadDir 'deshab-windows.wim'
$WindowsBootCapsule = Join-Path $EspDir 'boot\windows-esp'
$WindowsVmBootDir = Join-Path $EspDir 'boot\windows-vm'

# Legacy single-FAT32 ESP size helper (New-GptFat32Image). Dual-partition
# packing uses CODE/linux/pack_system_image.sh and sizes each partition
# from SYSTEM/ESP, SYSTEM/DATA and SYSTEM/WIN contents.
function Get-EspSizeMBFromSystem([string]$SourceDir) {
    $sum = (Get-ChildItem -LiteralPath $SourceDir -Recurse -File -Force |
        Measure-Object -Property Length -Sum).Sum
    if (-not $sum) { $sum = 0 }
    $contentMB = [int][Math]::Ceiling($sum / 1MB)
    $need = $contentMB + [int][Math]::Ceiling($contentMB * 0.15) + 256
    if ($need -lt 2048) { $need = 2048 }
    return $need
}
if ($env:ESP_SIZE_MB) {
    $EspSizeMB = [int]$env:ESP_SIZE_MB
} else {
    $EspSizeMB = Get-EspSizeMBFromSystem $EspDir
}

# 统一 Python 探测：本机 Python312 -> msys64 -> PATH 上的 python/python3。
function Find-Python {
    foreach ($c in @('C:\Users\林濬哲\AppData\Local\Programs\Python\Python312\python.exe',
                     'C:\msys64\mingw64\bin\python.exe', 'python', 'python3')) {
        try { return (Get-Command $c -ErrorAction Stop).Source } catch { }
    }
    return $null
}

function ConvertTo-WslUnixPath([string]$WinPath) {
    $full = [System.IO.Path]::GetFullPath($WinPath)
    if ($full -match '^(?<d>[A-Za-z]):\\(?<rest>.*)$') {
        $drive = $Matches['d'].ToLowerInvariant()
        $rest = $Matches['rest'] -replace '\\', '/'
        return "/mnt/$drive/$rest"
    }
    throw "Cannot map Windows path to WSL: $WinPath"
}

function Prepare-WindowsGuestPayload {
    if (-not $WindowsGuest) { return }

    if ($WindowsIso) {
        $prepareScript = Join-Path $Root 'tools\windows\prepare_windows_guest.ps1'
        if (-not (Test-Path -LiteralPath $prepareScript)) {
            throw "Missing Windows Guest preparation script: $prepareScript"
        }
        $prepareArgs = @{
            IsoPath = $WindowsIso
            OutputWim = $WindowsPreparedWim
            BootCapsuleDir = $WindowsBootCapsule
            EditionIndex = $WindowsEditionIndex
            WorkDir = $WindowsWorkDir
            ExpandedDir = $WinDir
            KeepExpanded = $true
        }
        if ($WindowsDrivers) { $prepareArgs.DriversDir = $WindowsDrivers }
        if ($WindowsGuestAgent) { $prepareArgs.GuestAgentDir = $WindowsGuestAgent }
        Write-Host '[build] Preparing Windows Guest from ISO...'
        & $prepareScript @prepareArgs
        if ($LASTEXITCODE -and $LASTEXITCODE -ne 0) {
            throw "Windows Guest preparation failed ($LASTEXITCODE)"
        }
    }

    if (-not (Test-Path -LiteralPath $WindowsPreparedWim)) {
        throw "Use -WindowsIso or provide cached WIM: $WindowsPreparedWim"
    }
    if (-not (Test-Path -LiteralPath (Join-Path $WindowsBootCapsule 'EFI'))) {
        throw "Windows boot capsule is missing: $WindowsBootCapsule\EFI"
    }
    Build-WindowsGuestEfiShim
    $capsuleBuilder = Join-Path $Root 'tools\windows\build_windows_boot_capsule.sh'
    if (-not (Test-Path -LiteralPath $capsuleBuilder)) {
        throw "Windows memory ESP builder is missing: $capsuleBuilder"
    }
    Write-Host '[build] Building Windows memory ESP and importing OVMF...'
    & wsl -u root -- bash `
        (ConvertTo-WslUnixPath $capsuleBuilder) `
        (ConvertTo-WslUnixPath $WindowsBootCapsule) `
        (ConvertTo-WslUnixPath $WindowsVmBootDir)
    if ($LASTEXITCODE -ne 0) {
        throw "Windows memory ESP/OVMF preparation failed ($LASTEXITCODE)"
    }
    Write-Host "[build] Windows Guest WIM: $WindowsPreparedWim"
    Write-Host "[build] Image layout: 25GiB disk, ESP 7GiB, DATA 3GiB, WIN remainder"
}

# GPT 三分区：p1 FAT32 ESP + p2 ext4 DATA + p3 NTFS WIN。
# SYSTEM/ 下一个目录就是一个分区，打包器原样拷贝；跨分区重复内容由
# SYSTEM/LINKS.CNF 声明。分区数量固定，不随目录内容增减。
function New-GptFat32Ext4Image([string]$SourceDir, [string]$ImagePath) {
    $scriptWin = Join-Path $Root 'CODE\linux\pack_system_image.sh'
    if (-not (Test-Path -LiteralPath $scriptWin)) {
        throw "Missing packer: $scriptWin"
    }
    if (-not (Get-Command wsl -ErrorAction SilentlyContinue)) {
        throw 'WSL is required to pack GPT FAT32+ext4 (mkfs.ext4).'
    }

    $guestScan = Join-Path $Root 'tools\desktop\scan_guest_menus.ps1'
    if (Test-Path -LiteralPath $guestScan) {
        Write-Host '[build] Scanning Linux and Windows start menus...'
        & $guestScan -RepoRoot $Root
        if ($LASTEXITCODE -and $LASTEXITCODE -ne 0) {
            throw "guest start menu scan failed ($LASTEXITCODE)"
        }
    }

    $imgDir = Split-Path -Parent $ImagePath
    if (-not (Test-Path -LiteralPath $imgDir)) {
        New-Item -ItemType Directory -Path $imgDir | Out-Null
    }

    $wslScript = ConvertTo-WslUnixPath $scriptWin
    $wslSys = ConvertTo-WslUnixPath $SourceDir
    $wslImg = "$(ConvertTo-WslUnixPath $imgDir)/$([System.IO.Path]::GetFileName($ImagePath))"

    # 有缓存 WIM 就直接装进 p3。整盘 25GiB（ESP 7 / DATA 3 / WIN 余下）由打包脚本决定。
    # wsl.exe 里的 wimlib/mkfs 会把告警写到 stderr；$ErrorActionPreference='Stop'
    # 会把它当成终止错误，在 WIM 解包途中直接杀掉打包进程（表现为
    # "pack_system_image.sh failed (1)" 且镜像没生成）。native 调用期间降为
    # Continue，成败统一由 $LASTEXITCODE 判定。
    $prevEap = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        if ((Test-Path -LiteralPath $WindowsPreparedWim)) {
            $wslWindowsWim = ConvertTo-WslUnixPath $WindowsPreparedWim
            Write-Host '[build] Packing 25GiB GPT: ESP 7GiB + DATA 3GiB + NTFS WIN (WIM)'
            & wsl -u root -- env `
                "DESHAB_WINDOWS_WIM=$wslWindowsWim" `
                'DESHAB_WINDOWS_INDEX=1' `
                bash $wslScript $wslSys $wslImg
        } else {
            # SYSTEM/WIN 有内容时先打 tar：既避开 9p 逐文件读取，也避开目录 ACL。
            $winTar = New-WinPartitionTar $WinDir (Join-Path $BuildTmp 'win_partition.tar')
            if ($winTar) {
                $wslWinTar = ConvertTo-WslUnixPath $winTar
                Write-Host '[build] Packing 25GiB GPT: ESP 7GiB + DATA 3GiB + NTFS WIN (tar)'
                & wsl -u root -- env `
                    "DESHAB_WIN_TAR=$wslWinTar" `
                    bash $wslScript $wslSys $wslImg
            } else {
                Write-Host '[build] Packing 25GiB GPT: ESP 7GiB + DATA 3GiB + NTFS WIN (empty)'
                & wsl -u root -- bash $wslScript $wslSys $wslImg
            }
        }
    } finally {
        $ErrorActionPreference = $prevEap
    }
    if ($LASTEXITCODE -ne 0) {
        throw "pack_system_image.sh failed ($LASTEXITCODE)"
    }
}

# 把 SYSTEM/WIN 打成单个 tar，供 WSL 侧解包进 p3。
#
# 为什么需要这一步（实测数据）：
#   · WSL 经 9p 读 D:\SYSTEM\WIN：1.4MB/s，且 Recovery 等目录直接
#     Permission denied（继承原系统 ACL）。12.4 万文件要数小时。
#   · 提权后的 Windows 侧 tar：61MB/s，9.76GB 只要 160 秒。
# 差 40 倍，所以必须让 Windows 侧打包，WSL 只读一个 tar 文件。
#
# 提权：SYSTEM/WIN 带着原系统 ACL（Medium 完整性下连枚举都被拒），
# 因此用 Start-Process -Verb RunAs 起提权进程（触发 UAC）。
# 已知会拒读的项（Windows 服务私有目录）不阻塞：tar 记 1 条错误后继续，
# 退出码 1 视为可接受，只在完全没产出时才算失败。
function New-WinPartitionTar([string]$SrcDir, [string]$TarPath) {
    if (-not (Test-Path -LiteralPath $SrcDir)) {
        Write-Host "[build] WIN: $SrcDir absent, p3 will be an empty NTFS volume"
        return $null
    }
    $probe = @(Get-ChildItem -LiteralPath $SrcDir -Force -ErrorAction SilentlyContinue)
    if ($probe.Count -eq 0) {
        Write-Host "[build] WIN: $SrcDir is empty, p3 will be an empty NTFS volume"
        return $null
    }

    $tarDir = Split-Path -Parent $TarPath
    if (-not (Test-Path $tarDir)) { New-Item -ItemType Directory -Force -Path $tarDir | Out-Null }

    $tarExe  = Join-Path $env:SystemRoot 'system32\tar.exe'
    if (-not (Test-Path $tarExe)) { $tarExe = 'tar.exe' }
    $errLog  = Join-Path $tarDir 'win_tar_err.txt'
    $timeLog = Join-Path $tarDir 'win_tar_time.txt'
    $bat     = Join-Path $tarDir 'win_tar.bat'
    $outer   = Join-Path $tarDir 'win_tar_outer.bat'
    foreach ($f in @($TarPath, $errLog, $timeLog)) {
        if (Test-Path -LiteralPath $f) { Remove-Item -LiteralPath $f -Force }
    }

    # 批处理里做重定向与计时：Start-Process 的 -ArgumentList 会把 > 当参数丢掉，
    # 所以重定向必须由批处理自己完成。
    [System.IO.File]::WriteAllLines($bat, @(
        '@echo off',
        "echo START %TIME% > `"$timeLog`"",
        "`"$tarExe`" -cf `"$TarPath`" -C `"$SrcDir`" --exclude `"./`$Recycle.Bin`" --exclude `"./System Volume Information`" . 2> `"$errLog`"",
        'echo TAR_EXIT=%ERRORLEVEL% >> "' + $timeLog + '"',
        "echo END %TIME% >> `"$timeLog`""
    ), [System.Text.Encoding]::ASCII)
    [System.IO.File]::WriteAllLines($outer, @('@echo off', "`"$bat`"", 'exit /b %ERRORLEVEL%'), [System.Text.Encoding]::ASCII)

    Write-Host "[build] WIN: archiving $SrcDir (UAC prompt expected)"
    Write-Host '[build]       (SYSTEM/WIN carries original Windows ACLs; elevation is required)'

    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    $proc = Start-Process -FilePath "$env:SystemRoot\system32\cmd.exe" `
        -ArgumentList "/c `"$outer`"" -Verb RunAs -Wait -PassThru -WindowStyle Hidden
    $sw.Stop()

    if (-not (Test-Path -LiteralPath $TarPath)) {
        throw "WIN archive was not produced (elevation refused or tar failed): $TarPath"
    }
    $sizeGB = (Get-Item -LiteralPath $TarPath).Length / 1GB
    if ($sizeGB -le 0) {
        throw "WIN archive is empty: $TarPath"
    }

    # tar 返回 1 通常是「个别文件读不了」；System32 里的服务私有目录属于此类。
    # 只要产出了有内容的归档就继续，但把被拒的项显示出来。
    $denied = 0
    if (Test-Path -LiteralPath $errLog) {
        $errs = @(Get-Content -LiteralPath $errLog -ErrorAction SilentlyContinue |
                  Where-Object { $_ -match 'Cannot stat|Permission denied' })
        $denied = $errs.Count
        if ($denied -gt 0) {
            Write-Host "[build] WIN: $denied path(s) unreadable even elevated (skipped):"
            $errs | Select-Object -First 5 | ForEach-Object { Write-Host "         $_" }
        }
    }

    Write-Host ("[build] WIN archive: {0:N2} GB in {1:N0}s" -f $sizeGB, $sw.Elapsed.TotalSeconds)
    return $TarPath
}

# Optional persistent rw volume for Linux guest (Phase 4: overlayfs upperdir).
# When SYSTEM/boot/linux-extra-rootfs.img is present, build.ps1 prints a notice;
# limine.conf is expected to declare it as a boot module (added in Phase 4).
$ExtraRootfsPath = Join-Path $EspDir 'boot\linux-extra-rootfs.img'

function Find-Tool($Name, $ExtraNames = @()) {
    $names = @($Name) + $ExtraNames
    foreach ($n in $names) {
        $cmd = Get-Command $n -ErrorAction SilentlyContinue
        if ($cmd) { return $cmd.Source }
    }

    $dirs = @(
        'C:\Program Files\LLVM\bin',
        'C:\Program Files (x86)\LLVM\bin',
        'C:\LLVM\bin',
        'D:\LLVM\bin',
        'D:\Program Files\LLVM\bin',
        'D:\Code\LLVM\bin',
        'C:\msys64\clang64\bin',
        'C:\msys64\mingw64\bin',
        'C:\mingw64\bin'
    )

    foreach ($dir in $dirs) {
        foreach ($n in $names) {
            $candidate = Join-Path $dir $n
            if (Test-Path $candidate) { return $candidate }
            if (-not $n.EndsWith('.exe')) {
                $candidateExe = Join-Path $dir "$n.exe"
                if (Test-Path $candidateExe) { return $candidateExe }
            }
        }
    }

    return $null
}

# 共享 .build_tmp 的对象名必须包含完整源路径：desktop/shell.c 与 DKM/shell/shell.c
# 同名时，旧逻辑会互相覆盖，导致 driver_init/driver_desc 重复符号。
function Get-BuildObjPath([string]$SourcePath) {
    $full = [System.IO.Path]::GetFullPath($SourcePath)
    $safe = ($full -replace '[:\\/\s]', '_')
    return (Join-Path $BuildTmp ($safe + '.o'))
}

function Build-DkmDriver([string]$SourcePath, [string]$OutputPath) {
    $obj = Get-BuildObjPath $SourcePath
    $outDir = Split-Path -Parent $OutputPath
    if (-not (Test-Path $outDir)) { New-Item -ItemType Directory -Force -Path $outDir | Out-Null }
    & $clang -target x86_64-unknown-none -std=c11 -ffreestanding -fno-builtin -fno-stack-protector -fno-pic -fno-pie -mcmodel=kernel -mno-red-zone -mno-sse -mno-sse2 -mno-mmx -msoft-float -m64 -Wall -Wextra -O2 -c $SourcePath -o $obj
    if ($LASTEXITCODE -ne 0) { throw "failed to compile DKM driver: $SourcePath" }
    & $lld -r -o $OutputPath $obj
    if ($LASTEXITCODE -ne 0) { throw "failed to link DKM driver: $OutputPath" }
    Write-Host "[build] DKM driver Output: $OutputPath"
}

# 多源 DKM 驱动（如 ath9k + wpa2_crypto）：逐文件编译后 ld -r 合并。
# 加 -I UTSM/include 是因为 desktop/cmd 等模块引用 <utsm/...> 公共头，
# 单源版 Build-DkmDriver 用不到但 Multi 版必须带，否则 appreg.c 找不到
# 'utsm/types.h'（曾表现为 fatal error: 'utsm/types.h' file not found）。
function Build-DkmDriverMulti([string[]]$SourcePaths, [string]$OutputPath) {
    $outDir = Split-Path -Parent $OutputPath
    if (-not (Test-Path $outDir)) { New-Item -ItemType Directory -Force -Path $outDir | Out-Null }
    $utsmInc = Join-Path $Root 'CODE\UTSM\include'
    $objs = @()
    foreach ($src in $SourcePaths) {
        $obj = Get-BuildObjPath $src
        & $clang -target x86_64-unknown-none -std=c11 -ffreestanding -fno-builtin -fno-stack-protector -fno-pic -fno-pie -mcmodel=kernel -mno-red-zone -mno-sse -mno-sse2 -mno-mmx -msoft-float -m64 -Wall -Wextra -I $utsmInc -O2 -c $src -o $obj
        if ($LASTEXITCODE -ne 0) { throw "failed to compile DKM driver source: $src" }
        $objs += $obj
    }
    & $lld -r -o $OutputPath @objs
    if ($LASTEXITCODE -ne 0) { throw "failed to link DKM driver: $OutputPath" }
    Write-Host "[build] DKM driver Output: $OutputPath"
}

function Set-Le16([byte[]]$Buffer, [int]$Offset, [int]$Value) {
    $Buffer[$Offset] = [byte]($Value -band 0xff)
    $Buffer[$Offset + 1] = [byte](($Value -shr 8) -band 0xff)
}

function Set-Le32([byte[]]$Buffer, [int]$Offset, [UInt64]$Value) {
    $Buffer[$Offset] = [byte]($Value -band 0xff)
    $Buffer[$Offset + 1] = [byte](($Value -shr 8) -band 0xff)
    $Buffer[$Offset + 2] = [byte](($Value -shr 16) -band 0xff)
    $Buffer[$Offset + 3] = [byte](($Value -shr 24) -band 0xff)
}

function Set-Le64([byte[]]$Buffer, [int]$Offset, [UInt64]$Value) {
    for ($i = 0; $i -lt 8; $i++) {
        $Buffer[$Offset + $i] = [byte](($Value -shr ($i * 8)) -band 0xff)
    }
}

function Write-At($Stream, [Int64]$Offset, [byte[]]$Data) {
    [void]$Stream.Seek($Offset, [System.IO.SeekOrigin]::Begin)
    $Stream.Write($Data, 0, $Data.Length)
}

function Get-Crc32([byte[]]$Data) {
    $crc = [uint32]4294967295
    foreach ($b in $Data) {
        $crc = $crc -bxor [uint32]$b
        for ($i = 0; $i -lt 8; $i++) {
            if (($crc -band 1) -ne 0) {
                $crc = [uint32](($crc -shr 1) -bxor 0xedb88320)
            } else {
                $crc = [uint32]($crc -shr 1)
            }
        }
    }
    return [uint32]($crc -bxor [uint32]4294967295)
}

function Test-ShortFatName([string]$Name) {
    if ($Name -cmatch '[a-z]') { return $false }
    $parts = $Name.Split('.')
    if ($parts.Count -gt 2) { return $false }
    if ($parts[0].Length -lt 1 -or $parts[0].Length -gt 8) { return $false }
    if ($parts.Count -eq 2 -and $parts[1].Length -gt 3) { return $false }
    return ($Name -cmatch '^[A-Z0-9_]+$') -or ($Name -cmatch '^[A-Z0-9_]+\.[A-Z0-9_]+$')
}

function New-ShortFatName([string]$LongName, $Used) {
    $upper = $LongName.ToUpperInvariant()
    if ((Test-ShortFatName $upper) -and -not $Used.ContainsKey($upper)) {
        $Used[$upper] = $true
        $parts = $upper.Split('.')
        $base = $parts[0].PadRight(8, ' ')
        $ext = ''
        if ($parts.Count -eq 2) { $ext = $parts[1] }
        return ($base + $ext.PadRight(3, ' '))
    }

    $dot = $upper.LastIndexOf('.')
    if ($dot -ge 0) {
        $baseRaw = $upper.Substring(0, $dot)
        $extRaw = $upper.Substring($dot + 1)
    } else {
        $baseRaw = $upper
        $extRaw = ''
    }

    $baseClean = ($baseRaw -replace '[^A-Z0-9]', '')
    $extClean = ($extRaw -replace '[^A-Z0-9]', '')
    if ($baseClean.Length -eq 0) { $baseClean = 'FILE' }
    if ($extClean.Length -gt 3) { $extClean = $extClean.Substring(0, 3) }

    for ($i = 1; $i -lt 1000; $i++) {
        $suffix = "~$i"
        $take = [Math]::Min(8 - $suffix.Length, $baseClean.Length)
        $candidateBase = $baseClean.Substring(0, $take) + $suffix
        $display = $candidateBase
        if ($extClean.Length -gt 0) { $display = "$candidateBase.$extClean" }
        if (-not $Used.ContainsKey($display)) {
            $Used[$display] = $true
            return ($candidateBase.PadRight(8, ' ') + $extClean.PadRight(3, ' '))
        }
    }

    throw "Unable to generate FAT short name for $LongName"
}

function Get-ShortNameBytes([string]$ShortName) {
    return [System.Text.Encoding]::ASCII.GetBytes($ShortName)
}

function Get-LfnChecksum([byte[]]$ShortBytes) {
    $sum = 0
    foreach ($b in $ShortBytes) {
        $sum = (((($sum -band 1) * 0x80) + ($sum -shr 1) + $b) -band 0xff)
    }
    return [byte]$sum
}

function New-LfnEntry([string]$Chunk, [int]$Order, [byte]$Checksum) {
    $entry = [byte[]]::new(32)
    for ($i = 0; $i -lt 32; $i++) { $entry[$i] = 0xff }
    $entry[0] = [byte]$Order
    $entry[11] = 0x0f
    $entry[12] = 0x00
    $entry[13] = $Checksum
    $entry[26] = 0x00
    $entry[27] = 0x00

    $positions = @(1,3,5,7,9,14,16,18,20,22,24,28,30)
    $chars = $Chunk.ToCharArray()
    for ($i = 0; $i -lt $positions.Count; $i++) {
        $pos = $positions[$i]
        if ($i -lt $chars.Length) {
            $code = [int][char]$chars[$i]
            $entry[$pos] = [byte]($code -band 0xff)
            $entry[$pos + 1] = [byte](($code -shr 8) -band 0xff)
        } elseif ($i -eq $chars.Length) {
            $entry[$pos] = 0x00
            $entry[$pos + 1] = 0x00
        }
    }
    return $entry
}

function New-ShortEntry([string]$ShortName, [byte]$Attr, [int]$Cluster, [uint32]$Size) {
    $entry = [byte[]]::new(32)
    $nameBytes = Get-ShortNameBytes $ShortName
    [Array]::Copy($nameBytes, 0, $entry, 0, 11)
    $entry[11] = $Attr
    Set-Le16 $entry 20 (($Cluster -shr 16) -band 0xffff)
    Set-Le16 $entry 26 ($Cluster -band 0xffff)
    Set-Le32 $entry 28 $Size
    return $entry
}

function Add-DirectoryEntry($Entries, [string]$Name, [byte]$Attr, [int]$Cluster, [uint32]$Size, $UsedNames) {
    $shortName = New-ShortFatName $Name $UsedNames
    $shortBytes = Get-ShortNameBytes $shortName
    # 用原始名（含大小写）判断是否生成 LFN：Test-ShortFatName 内部用
    # -cmatch '[a-z]' 检测小写字母，含小写的名字（如 limine）必须生成
    # LFN 才能在 Windows 上保留原始大小写显示。FAT32 查找仍不区分大小写。
    # 注意：拆成两步赋值——PowerShell 5.1 对 `-not (函数调用) -or (...)` 内联
    # 表达式解析异常返回 $null，分开赋值保证布尔短路正常。
    $isUpperShort = Test-ShortFatName $Name
    $needsLfn = (-not $isUpperShort) -or (($shortName.Trim() -replace ' +', '') -ne ($Name.ToUpperInvariant() -replace '\.', ''))

    if ($needsLfn) {
        $checksum = Get-LfnChecksum $shortBytes
        $chunks = @()
        for ($i = 0; $i -lt $Name.Length; $i += 13) {
            $len = [Math]::Min(13, $Name.Length - $i)
            $chunks += $Name.Substring($i, $len)
        }
        for ($i = $chunks.Count; $i -ge 1; $i--) {
            $order = $i
            if ($i -eq $chunks.Count) { $order = $order -bor 0x40 }
            [void]$Entries.Add((New-LfnEntry $chunks[$i - 1] $order $checksum))
        }
    }

    [void]$Entries.Add((New-ShortEntry $shortName $Attr $Cluster $Size))
}

function Get-GuidBytes([string]$GuidString) {
    return ([Guid]$GuidString).ToByteArray()
}

function New-GptHeader([UInt64]$CurrentLba, [UInt64]$BackupLba, [UInt64]$FirstUsable, [UInt64]$LastUsable, [byte[]]$DiskGuid, [UInt64]$EntriesLba, [uint32]$EntryCount, [uint32]$EntrySize, [uint32]$EntriesCrc) {
    $header = [byte[]]::new(512)
    [Array]::Copy([System.Text.Encoding]::ASCII.GetBytes('EFI PART'), 0, $header, 0, 8)
    Set-Le32 $header 8 0x00010000
    Set-Le32 $header 12 92
    Set-Le64 $header 24 $CurrentLba
    Set-Le64 $header 32 $BackupLba
    Set-Le64 $header 40 $FirstUsable
    Set-Le64 $header 48 $LastUsable
    [Array]::Copy($DiskGuid, 0, $header, 56, 16)
    Set-Le64 $header 72 $EntriesLba
    Set-Le32 $header 80 $EntryCount
    Set-Le32 $header 84 $EntrySize
    Set-Le32 $header 88 $EntriesCrc

    $crcData = [byte[]]::new(92)
    [Array]::Copy($header, 0, $crcData, 0, 92)
    Set-Le32 $crcData 16 0
    $crc = Get-Crc32 $crcData
    Set-Le32 $header 16 $crc
    return $header
}

# Legacy: whole SYSTEM/ on a single FAT32 ESP. Prefer New-GptFat32Ext4Image.
function New-GptFat32Image([string]$SourceDir, [string]$ImagePath, [int]$SizeMB = 128) {
    $bytesPerSector = 512
    $totalSectors = [UInt64](($SizeMB * 1024 * 1024) / $bytesPerSector)
    $lastLba = $totalSectors - 1
    $entryCount = [uint32]128
    $entrySize = [uint32]128
    $entrySectors = [UInt64](($entryCount * $entrySize) / $bytesPerSector)
    $firstUsable = [UInt64](2 + $entrySectors)
    $lastUsable = [UInt64]($lastLba - $entrySectors - 1)
    $partStart = [UInt64]2048
    $partEnd = $lastUsable
    $partSectors = [UInt64]($partEnd - $partStart + 1)
    $partitionOffset = [Int64]($partStart * $bytesPerSector)

    # 4KB clusters (8 sectors) on the 2GB default image; 32KB (64 sectors)
    # when SYSTEM/ is large enough that 65525 clusters still fit.
    # 32KB on a 2GB volume would drop below the FAT32 minimum cluster count.
    $sectorsPerCluster = 8
    if ($SizeMB -ge 4096) { $sectorsPerCluster = 64 }
    $reservedSectors = 32
    $numFats = 2
    $fatSectors = 1
    do {
        $dataSectors = [Int64]$partSectors - $reservedSectors - ($numFats * $fatSectors)
        $clusterCount = [int]($dataSectors / $sectorsPerCluster)
        $neededFatSectors = [int]((($clusterCount + 2) * 4 + $bytesPerSector - 1) / $bytesPerSector)
        if ($neededFatSectors -eq $fatSectors) { break }
        $fatSectors = $neededFatSectors
    } while ($true)

    if ($clusterCount -lt 65525) {
        throw "Invalid FAT32 cluster count: $clusterCount"
    }

    $fatOffset = [Int64]($partitionOffset + $reservedSectors * $bytesPerSector)
    $dataOffset = [Int64]($partitionOffset + ($reservedSectors + $numFats * $fatSectors) * $bytesPerSector)
    $clusterSize = $sectorsPerCluster * $bytesPerSector
    $fat = [UInt32[]]::new($clusterCount + 2)
    $fat[0] = 0x0ffffff8
    $fat[1] = 0x0fffffff
    $fat[2] = 0x0fffffff
    $script:fatNextCluster = 3

    function Allocate-Chain([Int64]$ByteCount) {
        $needed = [Math]::Max(1, [int](($ByteCount + $clusterSize - 1) / $clusterSize))
        $first = $script:fatNextCluster
        for ($i = 0; $i -lt $needed; $i++) {
            $cluster = $script:fatNextCluster
            $script:fatNextCluster++
            if ($script:fatNextCluster -ge $fat.Length) { throw 'FAT32 image is too small' }
            if ($i -eq $needed - 1) {
                $fat[$cluster] = 0x0fffffff
            } else {
                $fat[$cluster] = [UInt32]($cluster + 1)
            }
        }
        return $first
    }

    function Get-ClusterOffset([int]$Cluster) {
        return [Int64]($dataOffset + (($Cluster - 2) * $clusterSize))
    }

    function Write-FileContent($Stream, [string]$Path, [int]$FirstCluster) {
        $input = [System.IO.File]::OpenRead($Path)
        try {
            $buf = [byte[]]::new($clusterSize)
            $cluster = $FirstCluster
            $remaining = $input.Length
            while ($remaining -gt 0) {
                $chunk = [int][Math]::Min([int64]$clusterSize, [int64]$remaining)
                $n = $input.Read($buf, 0, $chunk)
                if ($n -le 0) { break }
                [void]$Stream.Seek((Get-ClusterOffset $cluster), [System.IO.SeekOrigin]::Begin)
                $Stream.Write($buf, 0, $n)
                $remaining -= $n
                if ($remaining -gt 0) { $cluster = $fat[$cluster] }
            }
        } finally {
            $input.Close()
        }
    }

    function Write-Directory($Stream, [string]$Path, [int]$SelfCluster, [int]$ParentCluster, [bool]$IsRoot) {
        $entries = [System.Collections.ArrayList]::new()
        $used = @{}

        if (-not $IsRoot) {
            [void]$entries.Add((New-ShortEntry '.          ' 0x10 $SelfCluster 0))
            [void]$entries.Add((New-ShortEntry '..         ' 0x10 $ParentCluster 0))
        }

        $items = Get-ChildItem -LiteralPath $Path -Force | Where-Object { $_.Name -notlike '*.tmp*' } | Sort-Object @{Expression={$_.PSIsContainer};Descending=$true}, Name

        # 两遍策略：先收集所有目录项（含 LFN），同时为子目录/文件分配簇链。
        # 子目录需要先分配簇，但目录项总数此时未知——先收集 entries，
        # 再根据 entries 总字节数为本目录分配足够簇，最后回写 FAT 链。
        # 注意：SelfCluster 已由调用方分配（根目录固定 cluster 2，子目录在调用前分配）。
        # 对于子目录，调用方只分配了 1 个簇——如果目录项超过 1 簇，需要扩展链。
        # 解决方案：先收集 entries + 分配子项簇，然后检查本目录需要的簇数，
        # 如果超过已分配的，追加簇并更新 FAT 链。

        foreach ($item in $items) {
            if ($item.PSIsContainer) {
                $childCluster = Allocate-Chain $clusterSize
                Add-DirectoryEntry $entries $item.Name 0x10 $childCluster 0 $used
                Write-Directory $Stream $item.FullName $childCluster $SelfCluster $false
            } else {
                if ($item.Length -ge 4GB) {
                    throw "FAT32 cannot store $($item.FullName) ($([int]($item.Length / 1MB))MB). Keep SYSTEM files under 4GiB."
                }
                $fileSize = [uint32]$item.Length
                $fileCluster = Allocate-Chain $item.Length
                Add-DirectoryEntry $entries $item.Name 0x20 $fileCluster $fileSize $used
                Write-FileContent $Stream $item.FullName $fileCluster
            }
        }

        # 计算本目录需要的簇数（目录项可能跨多簇）
        $entryBytes = $entries.Count * 32
        $neededClusters = [Math]::Max(1, [int](($entryBytes + $clusterSize - 1) / $clusterSize))
        $neededBytes = $neededClusters * $clusterSize

        # 如果本目录需要多簇，扩展 FAT 链（SelfCluster 是首簇）
        if ($neededClusters -gt 1) {
            $cur = $SelfCluster
            for ($i = 1; $i -lt $neededClusters; $i++) {
                $next = $script:fatNextCluster
                $script:fatNextCluster++
                if ($script:fatNextCluster -ge $fat.Length) { throw 'FAT32 image is too small' }
                $fat[$cur] = [UInt32]$next
                $cur = $next
            }
            $fat[$cur] = 0x0fffffff
        }

        $dirBytes = [byte[]]::new($neededBytes)
        $offset = 0
        foreach ($entry in $entries) {
            [Array]::Copy($entry, 0, $dirBytes, $offset, 32)
            $offset += 32
        }

        # 写入所有目录簇（按 FAT 链顺序）
        $writeCluster = $SelfCluster
        $bytesWritten = 0
        while ($bytesWritten -lt $neededBytes) {
            $chunk = [Math]::Min($clusterSize, $neededBytes - $bytesWritten)
            $chunkBytes = [byte[]]::new($clusterSize)
            [Array]::Copy($dirBytes, $bytesWritten, $chunkBytes, 0, $chunk)
            Write-At $Stream (Get-ClusterOffset $writeCluster) $chunkBytes
            $bytesWritten += $clusterSize
            if ($bytesWritten -lt $neededBytes) {
                $writeCluster = $fat[$writeCluster]
            }
        }
    }

    New-Item -ItemType Directory -Force -Path (Split-Path -Parent $ImagePath) | Out-Null
    $fs = [System.IO.File]::Open($ImagePath, [System.IO.FileMode]::Create, [System.IO.FileAccess]::ReadWrite, [System.IO.FileShare]::None)
    try {
        $fs.SetLength($SizeMB * 1024 * 1024)

        $mbr = [byte[]]::new(512)
        $mbr[446 + 4] = 0xee
        Set-Le32 $mbr (446 + 8) 1
        $protectiveSectors = [UInt64]($totalSectors - 1)
        if ($protectiveSectors -gt [UInt64]4294967295) { $protectiveSectors = [UInt64]4294967295 }
        Set-Le32 $mbr (446 + 12) $protectiveSectors
        $mbr[510] = 0x55
        $mbr[511] = 0xaa
        Write-At $fs 0 $mbr

        $partitionEntries = [byte[]]::new($entryCount * $entrySize)
        $espType = Get-GuidBytes 'c12a7328-f81f-11d2-ba4b-00a0c93ec93b'
        $partGuid = ([Guid]::NewGuid()).ToByteArray()
        [Array]::Copy($espType, 0, $partitionEntries, 0, 16)
        [Array]::Copy($partGuid, 0, $partitionEntries, 16, 16)
        Set-Le64 $partitionEntries 32 $partStart
        Set-Le64 $partitionEntries 40 $partEnd
        $nameBytes = [System.Text.Encoding]::Unicode.GetBytes('Deshab ESP')
        [Array]::Copy($nameBytes, 0, $partitionEntries, 56, $nameBytes.Length)
        $entriesCrc = Get-Crc32 $partitionEntries
        $diskGuid = ([Guid]::NewGuid()).ToByteArray()

        $primaryHeader = New-GptHeader 1 $lastLba $firstUsable $lastUsable $diskGuid 2 $entryCount $entrySize $entriesCrc
        $backupEntriesLba = [UInt64]($lastLba - $entrySectors)
        $backupHeader = New-GptHeader $lastLba 1 $firstUsable $lastUsable $diskGuid $backupEntriesLba $entryCount $entrySize $entriesCrc

        Write-At $fs ($bytesPerSector * 1) $primaryHeader
        Write-At $fs ($bytesPerSector * 2) $partitionEntries
        Write-At $fs ([Int64]($backupEntriesLba * $bytesPerSector)) $partitionEntries
        Write-At $fs ([Int64]($lastLba * $bytesPerSector)) $backupHeader

        $boot = [byte[]]::new(512)
        $boot[0] = 0xeb; $boot[1] = 0x58; $boot[2] = 0x90
        [Array]::Copy([System.Text.Encoding]::ASCII.GetBytes('DESHAB  '), 0, $boot, 3, 8)
        Set-Le16 $boot 11 $bytesPerSector
        $boot[13] = [byte]$sectorsPerCluster
        Set-Le16 $boot 14 $reservedSectors
        $boot[16] = [byte]$numFats
        Set-Le16 $boot 17 0
        Set-Le16 $boot 19 0
        $boot[21] = 0xf8
        Set-Le16 $boot 22 0
        Set-Le16 $boot 24 63
        Set-Le16 $boot 26 255
        Set-Le32 $boot 28 $partStart
        Set-Le32 $boot 32 $partSectors
        Set-Le32 $boot 36 $fatSectors
        Set-Le16 $boot 40 0
        Set-Le16 $boot 42 0
        Set-Le32 $boot 44 2
        Set-Le16 $boot 48 1
        Set-Le16 $boot 50 6
        $boot[64] = 0x80
        $boot[66] = 0x29
        Set-Le32 $boot 67 0x44534842
        [Array]::Copy([System.Text.Encoding]::ASCII.GetBytes('DESHAB     '), 0, $boot, 71, 11)
        [Array]::Copy([System.Text.Encoding]::ASCII.GetBytes('FAT32   '), 0, $boot, 82, 8)
        $boot[510] = 0x55; $boot[511] = 0xaa
        Write-At $fs $partitionOffset $boot
        Write-At $fs ($partitionOffset + 6 * $bytesPerSector) $boot

        $fsinfo = [byte[]]::new(512)
        Set-Le32 $fsinfo 0 0x41615252
        Set-Le32 $fsinfo 484 0x61417272
        Set-Le32 $fsinfo 488 4294967295
        Set-Le32 $fsinfo 492 3
        $fsinfo[508] = 0x00; $fsinfo[509] = 0x00; $fsinfo[510] = 0x55; $fsinfo[511] = 0xaa
        Write-At $fs ($partitionOffset + $bytesPerSector) $fsinfo
        Write-At $fs ($partitionOffset + 7 * $bytesPerSector) $fsinfo

        Write-Directory $fs $SourceDir 2 2 $true

        $fatBytes = [byte[]]::new($fatSectors * $bytesPerSector)
        for ($i = 0; $i -lt $fat.Length; $i++) {
            $off = $i * 4
            if ($off + 3 -ge $fatBytes.Length) { break }
            Set-Le32 $fatBytes $off $fat[$i]
        }
        Write-At $fs $fatOffset $fatBytes
        Write-At $fs ($fatOffset + $fatSectors * $bytesPerSector) $fatBytes
    }
    finally {
        $fs.Close()
    }

    Write-Host "[build] GPT + FAT32 ESP IMG: $ImagePath"
}

# ZTS 模块：clang 编译 -> ld.lld -r（ET_REL）-> mkzts.py 注入 760B 头。
# 参数与 CODE/zts/mkzts.py 对齐：name/uuid/desc/major/minor/patch/category。
function Build-ZtsModule([string]$SourcePath, [string]$OutputPath, [string]$Name,
                         [string]$Uuid, [string]$Desc, [int]$Major, [int]$Minor,
                         [int]$Patch, [int]$Category, [string[]]$ExtraSources = @()) {
    $outDir = Split-Path -Parent $OutputPath
    if (-not (Test-Path $outDir)) { New-Item -ItemType Directory -Force -Path $outDir | Out-Null }

    $base = [System.IO.Path]::GetFileNameWithoutExtension($SourcePath)
    $obj = Join-Path $BuildTmp ($base + '.zts.o')
    $rel = Join-Path $BuildTmp ($base + '.zts.rel')
    $objs = @()

    # 模块 include 面：CODE/zts/include（zts_module.h）+ UTSM 公共头
    $ztsInc = Join-Path $Root 'CODE\zts\include'
    $utsmInc = Join-Path $Root 'CODE\UTSM\include'

    $sources = @($SourcePath) + @($ExtraSources)
    foreach ($src in $sources) {
        # 多源模块使用源文件名生成对象，避免两个 sec_core.c 互相覆盖。
        $srcBase = [System.IO.Path]::GetFileNameWithoutExtension($src)
        $srcObj = if ($src -eq $SourcePath) { $obj } else { Join-Path $BuildTmp ($base + '.' + $srcBase + '.zts.o') }
        & $clang -target x86_64-unknown-none -std=c11 -ffreestanding -fno-builtin `
            -fno-stack-protector -fno-pic -fno-pie -mcmodel=kernel -mno-red-zone `
            -mno-sse -mno-sse2 -mno-mmx -msoft-float -m64 -Wall -Wextra `
            -I $ztsInc -I $utsmInc -O2 `
            -c $src -o $srcObj
        if ($LASTEXITCODE -ne 0) { throw "failed to compile ZTS module: $src" }
        $objs += $srcObj
    }

    & $lld -r -o $rel @objs
    if ($LASTEXITCODE -ne 0) { throw "failed to link ZTS module: $rel" }

    $mkzts = Join-Path $Root 'CODE\zts\mkzts.py'
    if (-not (Test-Path $mkzts)) { throw "Missing ZTS packer: $mkzts" }

    $py = Find-Python
    $args = @($mkzts, '--in', $rel, '--out', $OutputPath,
              '--name', $Name, '--desc', $Desc, '--uuid', $Uuid,
              '--major', "$Major", '--minor', "$Minor", '--patch', "$Patch",
              '--category', "$Category")
    if ($py) {
        & $py @args
    } else {
        # 回退 WSL python3
        $wslArgs = $args | ForEach-Object { if ($_ -match '^[A-Za-z]:\\') { ($_ -replace '\\','/') -replace '^([A-Za-z]):','/mnt/$1' } else { $_ } }
        & wsl python3 @($wslArgs | ForEach-Object { if ($_ -cmatch '^/mnt/[a-z]/') { $_.ToLower() } else { $_ } })
    }
    if ($LASTEXITCODE -ne 0) { throw "mkzts.py failed for $OutputPath" }
    Write-Host "[build] ZTS module: $OutputPath"
}

# CODE/boot/main.c -> SYSTEM/ESP/EFI/BOOT/BOOTX64.EFI
# clang 走 windows-msvc target（EFI ABI），lld-link 产出 PE32+ EFI application。
# 引导器负责读 ESP、建页表、伪造 Limine 响应、ExitBootServices 后跳 UTSM，
# 因此它必须早于打包生成，且产物落在 p1 FAT32 上。
function Build-EfiBootStub {
    $src = Join-Path $Root 'CODE\boot\main.c'
    if (-not (Test-Path $src)) { throw "Missing EFI bootloader source: $src" }

    $outDir = Join-Path $EspDir 'EFI\BOOT'
    if (-not (Test-Path $outDir)) { New-Item -ItemType Directory -Force -Path $outDir | Out-Null }
    $out = Join-Path $outDir 'BOOTX64.EFI'
    $obj = Join-Path $BuildTmp 'boot_main.obj'

    $clangExe = Find-Tool 'clang'
    $lldLink  = Find-Tool 'lld-link'
    if (-not $clangExe) { throw 'clang not found (needed to build BOOTX64.EFI)' }
    if (-not $lldLink)  { throw 'lld-link not found (needed to build BOOTX64.EFI)' }

    & $clangExe -target x86_64-pc-windows-msvc -ffreestanding -fno-stack-protector `
        -fshort-wchar -mno-red-zone -O2 -c $src -o $obj
    if ($LASTEXITCODE -ne 0) { throw "failed to compile EFI bootloader: $src" }

    & $lldLink /subsystem:efi_application /entry:efi_main /nodefaultlib `
        /out:$out $obj
    if ($LASTEXITCODE -ne 0) { throw "failed to link EFI bootloader: $out" }

    Write-Host "[build] EFI bootloader Output: $out"
}

function Build-WindowsGuestEfiShim {
    $src = Join-Path $Root 'CODE\windows_bootstrap\main.c'
    if (-not (Test-Path -LiteralPath $src)) {
        throw "Missing Windows guest EFI shim source: $src"
    }
    $outDir = Join-Path $WindowsBootCapsule 'EFI\BOOT'
    New-Item -ItemType Directory -Force -Path $outDir | Out-Null
    $out = Join-Path $outDir 'BOOTX64.EFI'
    $obj = Join-Path $BuildTmp 'windows_bootstrap.obj'
    $clangExe = Find-Tool 'clang'
    $lldLink = Find-Tool 'lld-link'
    if (-not $clangExe -or -not $lldLink) {
        throw 'clang/lld-link are required for the Windows guest EFI shim.'
    }
    & $clangExe -target x86_64-pc-windows-msvc -ffreestanding `
        -fno-stack-protector -fshort-wchar -mno-red-zone -O2 `
        -c $src -o $obj
    if ($LASTEXITCODE -ne 0) {
        throw "failed to compile Windows guest EFI shim: $src"
    }
    & $lldLink /subsystem:efi_application /entry:efi_main /nodefaultlib `
        /out:$out $obj
    if ($LASTEXITCODE -ne 0) {
        throw "failed to link Windows guest EFI shim: $out"
    }
    Write-Host "[build] Windows guest EFI shim: $out"
}

# Convert a raw GPT disk image to a fixed VHD by appending the 512-byte VHD
# footer. Fixed VHD = raw data + footer, so this is a cheap copy + footer.
# Windows can mount the result natively (double-click / Mount-DiskImage).
function ConvertTo-FixedVhd([string]$RawImage, [string]$VhdPath) {
    if (-not (Test-Path $RawImage)) { throw "Raw image not found: $RawImage" }
    Copy-Item -LiteralPath $RawImage -Destination $VhdPath -Force
    $fs = [System.IO.File]::Open($VhdPath, [System.IO.FileMode]::Open,
        [System.IO.FileAccess]::ReadWrite, [System.IO.FileShare]::None)
    try {
        $size = $fs.Length
        $totalSectors = [UInt64]($size / 512)

        $footer = [byte[]]::new(512)
        [Array]::Copy([System.Text.Encoding]::ASCII.GetBytes('conectix'), 0, $footer, 0, 8)
        Set-Le32 $footer 8 0x00000002          # features
        Set-Le32 $footer 12 0x00010000         # file format version
        Set-Le64 $footer 16 ([UInt64]::MaxValue) # data offset: fixed disk
        $epoch = [DateTime]::new(2000, 1, 1, 0, 0, 0, [DateTimeKind]::Utc)
        Set-Le32 $footer 24 ([UInt64][Math]::Max(0, [int]([DateTime]::UtcNow - $epoch).TotalSeconds))
        [Array]::Copy([System.Text.Encoding]::ASCII.GetBytes('dshb'), 0, $footer, 28, 4)
        Set-Le32 $footer 32 0x00010000         # creator version
        [Array]::Copy([System.Text.Encoding]::ASCII.GetBytes('Wi2k'), 0, $footer, 36, 4)
        Set-Le64 $footer 40 ([UInt64]$size)    # original size
        Set-Le64 $footer 48 ([UInt64]$size)    # current size

        # Disk geometry (VHD layout is big-endian here: 2-byte cylinders + 1 head + 1 spt)
        $spt = 0; $h = 0
        if ($totalSectors -ge 65535 * 16 * 255) { $spt = 255; $h = 16 }
        elseif ($totalSectors -ge 65535 * 16 * 17) { $spt = 63; $h = 16 }
        else { $spt = 17; $h = 16 }
        $c = [UInt64][Math]::Floor([double]$totalSectors / ($h * $spt))
        if ($c -gt 65535) { $c = 65535 }
        $footer[56] = [byte](($c -shr 8) -band 0xFF)
        $footer[57] = [byte]($c -band 0xFF)
        $footer[58] = [byte]$h
        $footer[59] = [byte]$spt

        Set-Le32 $footer 60 2                   # disk type: fixed
        [Array]::Copy(([Guid]::NewGuid()).ToByteArray(), 0, $footer, 68, 16)
        $footer[84] = 0                         # saved state: normal

        # Checksum: one's complement of the uint32 sum over the whole footer
        $sum = [UInt64]0
        for ($i = 0; $i -lt 512; $i += 4) {
            $sum = ($sum + [BitConverter]::ToUInt32($footer, $i)) -band 0xFFFFFFFF
        }
        Set-Le32 $footer 64 ((0xFFFFFFFF -bxor $sum) -band 0xFFFFFFFF)

        [void]$fs.Seek(0, [System.IO.SeekOrigin]::End)
        $fs.Write($footer, 0, 512)
    } finally {
        $fs.Close()
    }
    Write-Host "[build] VHD (Windows mountable): $VhdPath"
}

# Build a single image variant (dev/release/realtest/ne): inject FUCK + firstInit.txt from
# build/configs/<variant>/ into SYSTEM/, then package via New-GptFat32Ext4Image.
# If $ImagePath is $null, only injects config without packaging (used to
# restore SYSTEM dir to dev config after dual-image build).
# NOTE: configs/<variant> dir may be absent; then SYSTEM is packaged as-is.
function Build-ImageVariant([string]$VariantName, [string]$ImagePath) {
    $cfgDir = Join-Path $ConfigsDir $VariantName

    if (Test-Path $cfgDir) {
        $fuckSrc = Join-Path $cfgDir 'FUCK'
        $fuckDst = Join-Path $EspDir 'system\deshab64\FUCK'
        $fiSrc   = Join-Path $cfgDir 'firstInit.txt'
        $fiDst   = Join-Path $EspDir 'system\user\use\firstInit.txt'

        if (-not (Test-Path $fuckSrc)) { throw "Missing FUCK template: $fuckSrc" }
        if (-not (Test-Path $fiSrc))   { throw "Missing firstInit.txt template: $fiSrc" }

        Copy-Item -LiteralPath $fuckSrc -Destination $fuckDst -Force
        Copy-Item -LiteralPath $fiSrc   -Destination $fiDst   -Force
        Write-Host "[build] Injected config variant=$VariantName (FUCK + firstInit.txt)"
    } else {
        Write-Host "[build] WARN: configs/$VariantName absent, packaging SYSTEM as-is"
    }

    if ($ImagePath) {
        Write-Host '[build] Packaging SYSTEM/{ESP,DATA,WIN} as GPT: p1 FAT32 ESP + p2 ext4 DATA + p3 NTFS WIN'
        New-GptFat32Ext4Image $SystemDir $ImagePath
        if ($Vhd) {
            $vhdPath = [System.IO.Path]::ChangeExtension($ImagePath, '.vhd')
            ConvertTo-FixedVhd $ImagePath $vhdPath
        }
    }
}

Write-Host '[build] Building UTSM kernel...'

# VSCode integration Phase 0 hook: detect optional persistent rw volume for
# Linux guest. The actual virtio-blk backend wiring is added in Phase 4.
if (Test-Path $ExtraRootfsPath) {
    Write-Host "[build] NOTE: linux-extra-rootfs.img present at $ExtraRootfsPath"
    Write-Host '[build]       (Phase 4 will wire it as /dev/vdc for overlayfs upperdir)'
}

$clang = Find-Tool 'clang'
$lld = Find-Tool 'ld.lld'
$make = Find-Tool 'make' @('mingw32-make')

if (-not $clang) {
    throw 'clang was not found. Install LLVM/Clang or provide a freestanding x86_64 ELF toolchain.'
}

if (-not $lld) {
    throw 'ld.lld was not found. Install LLVM lld or provide a compatible linker.'
}

if (-not $make) {
    throw 'make was not found. Install make.'
}

Write-Host "[build] clang: $clang"
Write-Host "[build] ld.lld: $lld"
Write-Host "[build] make: $make"

New-Item -ItemType Directory -Force -Path $BuildTmp | Out-Null
$env:TMP = $BuildTmp
$env:TEMP = $BuildTmp

# Ensure make can find sh.exe + Unix tools (mkdir, etc.).
# MAKEFILEs use `mkdir -p` which cmd.exe cannot run; mingw32-make needs sh.exe
# in PATH. Git for Windows' usr/bin provides a complete sh + coreutils set.
foreach ($shDir in @('C:\Program Files\Git\usr\bin', 'C:\msys64\usr\bin')) {
    if ((Test-Path (Join-Path $shDir 'sh.exe')) -and ($env:PATH -notlike "*$shDir*")) {
        $env:PATH = "$shDir;$env:PATH"
        Write-Host "[build] Added Unix tools dir to PATH: $shDir"
        break
    }
}

Push-Location $UtsmDir
try {
    & $make -f MAKEFILE "CC=$clang" "LD=$lld"
    if ($LASTEXITCODE -ne 0) {
        throw "make UTSM failed with exit code $LASTEXITCODE"
    }
}
finally {
    Pop-Location
}

# P5 万物互联：DSK (CODE/dsk) 已退役——logo_data.c 生成与 DSK make 一并移除。
# 启动 splash 由 session.drv 承担（文本版，见 STATUS 简化项）。

# Generate panic_logo_data.inc from TEXTURES/panic/machmagic.png
$PanicLogoPng = Join-Path $Root 'TEXTURES\panic\machmagic.png'
$PanicLogoInc = Join-Path $UtsmDir 'kernel\panic_logo_data.inc'
$PanicGenPy   = Join-Path $UtsmDir 'kernel\gen_panic_logo.py'
if (Test-Path $PanicLogoPng) {
    $Python = $null
    foreach ($p in @('C:\Users\林濬哲\AppData\Local\Programs\Python\Python312\python.exe',
                     'C:\msys64\mingw64\bin\python.exe',
                     'python', 'python3')) {
        try { $cmd = Get-Command $p -ErrorAction Stop; $Python = $cmd.Source; break } catch {}
    }
    if ($Python) {
        if (-not (Test-Path $PanicLogoInc) -or ((Get-Item $PanicLogoPng).LastWriteTime -gt (Get-Item $PanicLogoInc).LastWriteTime)) {
            Write-Host '[build] Generating panic_logo_data.inc from machmagic.png...'
            & $Python $PanicGenPy $PanicLogoPng $PanicLogoInc
            if ($LASTEXITCODE -ne 0) { Write-Host '[build] WARNING: panic_logo_data.inc generation failed, using existing file' }
        }
    } else {
        Write-Host '[build] WARNING: Python not found, cannot regenerate panic_logo_data.inc'
    }
} else {
    Write-Host '[build] WARNING: TEXTURES/panic/machmagic.png not found (panic screen keeps embedded data)'
}

# Generate desktop textures (PNG/webP -> raw RGBA for the desktop material pack)
$GenTex = Join-Path $Root 'CODE\desktop\gen_textures.py'
if (Test-Path $GenTex) {
    $TexSrc   = Join-Path $EspDir 'system\deshab64\desktop\textures\startMenuLogo.png'
    $TexStamp = Join-Path $EspDir 'system\deshab64\desktop\textures\startMenuLogo.rgba'
    $needTex = -not (Test-Path $TexStamp)
    if ($needTex -and (Test-Path $TexSrc) -and (Test-Path $TexStamp)) {
        $needTex = (Get-Item $TexSrc).LastWriteTime -gt (Get-Item $TexStamp).LastWriteTime
    }
    if ($needTex) {
        Write-Host '[build] Generating desktop textures (gen_textures.py)...'
        $texDone = $false
        $Python = $null
        foreach ($p in @('C:\Users\林濬哲\AppData\Local\Programs\Python\Python312\python.exe',
                         'C:\msys64\mingw64\bin\python.exe',
                         'python', 'python3')) {
            try { $cmd = Get-Command $p -ErrorAction Stop; $Python = $cmd.Source; break } catch {}
        }
        if ($Python) {
            & $Python $GenTex
            if ($LASTEXITCODE -eq 0) { $texDone = $true }
        }
        if (-not $texDone) {
            # Fallback: WSL python3 (has Pillow on this machine)
            $wslPath = ($GenTex -replace '^([A-Za-z]):', '/mnt/$1').ToLower()
            & wsl python3 $wslPath
            if ($LASTEXITCODE -eq 0) { $texDone = $true }
        }
        if (-not $texDone) {
            Write-Host '[build] WARNING: desktop texture generation failed (material pack may be incomplete)'
        }
    }
}

# Generate MC 材质包（MCPACK.BIN：53 张 16x16 tile，3D 房间桌面与 2D 外壳共用）
$GenMCP   = Join-Path $Root 'CODE\desktop\gen_mcpack.py'
$McpackOut = Join-Path $EspDir 'system\deshab64\desktop\textures\MCPACK.BIN'
if ((Test-Path $GenMCP) -and (-not (Test-Path $McpackOut) -or
        ((Get-Item $GenMCP).LastWriteTime -gt (Get-Item $McpackOut).LastWriteTime))) {
    Write-Host '[build] Generating MC material pack (gen_mcpack.py)...'
    $mcDone = $false
    $Python = $null
    foreach ($p in @('C:\Users\林濬哲\AppData\Local\Programs\Python\Python312\python.exe',
                     'C:\msys64\mingw64\bin\python.exe', 'python', 'python3')) {
        try { $cmd = Get-Command $p -ErrorAction Stop; $Python = $cmd.Source; break } catch {}
    }
    if ($Python) {
        & $Python $GenMCP
        if ($LASTEXITCODE -eq 0) { $mcDone = $true }
    }
    if (-not $mcDone) {
        Write-Host '[build] WARNING: gen_mcpack.py failed (3D/2D fallback to procedural textures)'
    }
}
# Generate CJK bitmap font packs (.dbf) for the desktop / login / FirstInit.
# CODE/font/mkfont.py renders a TTF (GB2312 + ASCII by default) into the packed
# .dbf format read by CODE/font/dbf.h. Same class of artifact as the textures
# above: generated, gitignored (*.dbf), and therefore MUST be produced here —
# nothing else in the build regenerates it. Without it the desktop panics with
# DESK-E04 FONT PACK MISSING ([f32io] read_to rc=-3 on system/font/simhei_16.dbf).
$GenFont  = Join-Path $Root 'CODE\font\mkfont.py'
$FontTtf  = Join-Path $EspDir 'system\font\simhei.ttf'
if ((Test-Path $GenFont) -and (Test-Path $FontTtf)) {
    $fontPacks = @(
        @{ Name = 'simhei_16.dbf'; Size = 16 },
        @{ Name = 'simhei_24.dbf'; Size = 24 }
    )
    $fontTodo = @()
    foreach ($fp in $fontPacks) {
        $out = Join-Path $EspDir ("system\font\" + $fp.Name)
        if (-not (Test-Path $out) -or
            ((Get-Item $FontTtf).LastWriteTime -gt (Get-Item $out).LastWriteTime)) {
            $fontTodo += ,@($fp.Name, $fp.Size, $out)
        }
    }
    if ($fontTodo.Count -gt 0) {
        Write-Host "[build] Generating CJK bitmap fonts ($($fontTodo.Count) pack(s))..."
        $Python = $null
        foreach ($p in @('python', 'python3',
                         'C:\msys64\mingw64\bin\python.exe')) {
            try { $cmd = Get-Command $p -ErrorAction Stop; $Python = $cmd.Source; break } catch {}
        }
        foreach ($job in $fontTodo) {
            $fname = $job[0]; $fsize = $job[1]; $fout = $job[2]
            $ok = $false
            if ($Python) {
                & $Python $GenFont $FontTtf $fsize $fout
                if ($LASTEXITCODE -eq 0) { $ok = $true }
            }
            if (-not $ok) {
                # Fallback: WSL python3 (has Pillow on this machine)
                $py = ($GenFont -replace '^([A-Za-z]):', '/mnt/$1')
                $tt = ($FontTtf -replace '^([A-Za-z]):', '/mnt/$1')
                $ou = ($fout    -replace '^([A-Za-z]):', '/mnt/$1')
                & wsl python3 $py $tt $fsize $ou
                if ($LASTEXITCODE -eq 0) { $ok = $true }
            }
            if (-not $ok) {
                Write-Host "[build] WARNING: font pack generation failed: $fname (desktop will panic DESK-E04)"
            }
        }
    }
}
if (-not (Test-Path $Output)) {
    throw "UTSM build did not produce $Output"
}

$FirstInitDir = Join-Path $Root 'CODE\firstInit'
$FirstInitOutput = Join-Path $EspDir 'system\user\use\FirstInit.elf'

Write-Host '[build] Building FirstInit.elf...'
try {
    & $make -C "$FirstInitDir" -f MAKEFILE "CC=$clang" "LD=$lld"
    if ($LASTEXITCODE -ne 0) {
        throw "make FirstInit failed with exit code $LASTEXITCODE"
    }
}
finally {
}

if (-not (Test-Path $FirstInitOutput)) {
    throw "FirstInit build did not produce $FirstInitOutput"
}
Write-Host "[build] FirstInit Output: $FirstInitOutput"

$LoginDir = Join-Path $Root 'CODE\login'
$LoginOutput = Join-Path $EspDir 'system\user\use\login.elf'

Write-Host '[build] Building login.elf...'
try {
    & $make -C "$LoginDir" -f MAKEFILE "CC=$clang" "LD=$lld"
    if ($LASTEXITCODE -ne 0) {
        throw "make login failed with exit code $LASTEXITCODE"
    }
}
finally {
}

if (-not (Test-Path $LoginOutput)) {
    throw "login build did not produce $LoginOutput"
}
Write-Host "[build] login Output: $LoginOutput"

$MouseDir = Join-Path $Root 'CODE\mouse'
$MouseOutput = Join-Path $EspDir 'system\deshab64\mouse\mouseInit.elf'

Write-Host '[build] Building mouseInit.elf...'
try {
    & $make -C "$MouseDir" -f MAKEFILE "CC=$clang" "LD=$lld"
    if ($LASTEXITCODE -ne 0) {
        throw "make mouseInit failed with exit code $LASTEXITCODE"
    }
}
finally {
}

if (-not (Test-Path $MouseOutput)) {
    throw "mouseInit build did not produce $MouseOutput"
}
Write-Host "[build] mouseInit Output: $MouseOutput"

$NetmanDir = Join-Path $Root 'CODE\netman'
$NetmanOutput = Join-Path $EspDir 'system\deshab64\network\netman.elf'

Write-Host '[build] Building netman.elf...'
try {
    & $make -C "$NetmanDir" -f MAKEFILE "CC=$clang" "LD=$lld"
    if ($LASTEXITCODE -ne 0) {
        throw "make netman failed with exit code $LASTEXITCODE"
    }
}
finally {
}

if (-not (Test-Path $NetmanOutput)) {
    throw "netman build did not produce $NetmanOutput"
}
Write-Host "[build] netman Output: $NetmanOutput"

$ShellDir = Join-Path $Root 'CODE\shell'
$ShellOutput = Join-Path $EspDir 'system\deshab64\shell.elf'

Write-Host '[build] Building shell.elf...'
try {
    & $make -C "$ShellDir" -f MAKEFILE "CC=$clang" "LD=$lld"
    if ($LASTEXITCODE -ne 0) {
        throw "make shell failed with exit code $LASTEXITCODE"
    }
}
finally {
}

if (-not (Test-Path $ShellOutput)) {
    throw "shell build did not produce $ShellOutput"
}
Write-Host "[build] shell Output: $ShellOutput"

$DesktopDir = Join-Path $Root 'CODE\desktop'
$DesktopOutput = Join-Path $EspDir 'system\deshab64\desktop.elf'

Write-Host '[build] Building desktop.elf...'
try {
    & $make -C "$DesktopDir" -f MAKEFILE "CC=$clang" "LD=$lld"
    if ($LASTEXITCODE -ne 0) {
        throw "make desktop failed with exit code $LASTEXITCODE"
    }
}
finally {
}

if (-not (Test-Path $DesktopOutput)) {
    throw "desktop build did not produce $DesktopOutput"
}
Write-Host "[build] desktop Output: $DesktopOutput"

# ---------- CMD (Windows-style command line + PE/EXE compat) ----------
$CmdDir = Join-Path $Root 'CODE\cmd'
$CmdOutput = Join-Path $EspDir 'system\deshab64\cmd.elf'

Write-Host '[build] Building cmd.elf...'
try {
    & $make -C "$CmdDir" -f MAKEFILE "CC=$clang" "LD=$lld"
    if ($LASTEXITCODE -ne 0) {
        throw "make cmd failed with exit code $LASTEXITCODE"
    }
}
finally {
}

if (-not (Test-Path $CmdOutput)) {
    throw "cmd build did not produce $CmdOutput"
}
Write-Host "[build] cmd Output: $CmdOutput"

# ---------- Tool applications ----------
$ToolsDir = Join-Path $Root 'CODE\tools'
$ToolsOutDir = Join-Path $EspDir 'system\deshab64\tools'

$toolApps = @('editor', 'fileman', 'browser', 'curl', 'ping', 'settings', 'diskinfo')

foreach ($tool in $toolApps) {
    $toolDir = Join-Path $ToolsDir $tool
    $toolMake = Join-Path $toolDir 'MAKEFILE'
    if (Test-Path $toolMake) {
        Write-Host "[build] Building ${tool}.elf..."
        try {
            & $make -C "$toolDir" -f MAKEFILE "CC=$clang" "LD=$lld"
            if ($LASTEXITCODE -ne 0) {
                Write-Host "[build] WARNING: make $tool failed with exit code $LASTEXITCODE"
            }
        }
        finally {
        }
    }
}

Write-Host '[build] Building DKM framebuffer driver...'
Build-DkmDriver (Join-Path $Root 'CODE\DKM\console_fb\console_fb.c') (Join-Path $EspDir 'driver\console\console_fb.drv')

# stage0: platform + bus — timer 提供 PIT 校准，acpi 枚举 RSDP/XSDT，pci 扫描配置空间。
# 这三个驱动 manifest.json 里是必需的；055c521 把它们从 git 移除后此处必须重新编译，
# 否则 limine 会 panic「Failed to open module boot():/driver/platform/timer.drv」。
Write-Host '[build] Building DKM platform/bus drivers...'
Build-DkmDriver (Join-Path $Root 'CODE\DKM\timer\timer.c') (Join-Path $EspDir 'driver\platform\timer.drv')
Build-DkmDriver (Join-Path $Root 'CODE\DKM\acpi\acpi.c')   (Join-Path $EspDir 'driver\platform\acpi.drv')
Build-DkmDriver (Join-Path $Root 'CODE\DKM\pci\pci.c')     (Join-Path $EspDir 'driver\bus\pci.drv')

# B7: apic.drv 纳入构建 (原 platform/apic.drv 为预置二进制, 不随 apic.c 更新)
Write-Host '[build] Building DKM platform apic driver...'
Build-DkmDriver (Join-Path $Root 'CODE\DKM\apic\apic.c') (Join-Path $EspDir 'driver\platform\apic.drv')

Write-Host '[build] Building DKM heap driver...'
Build-DkmDriver (Join-Path $Root 'CODE\DKM\heap\heap.c') (Join-Path $EspDir 'driver\heap\heap.drv')

# OmerataOS 代码精华融合（原生 64 位 DKM 重写，零 libc；详见 docs/RE/OmerataOS代码精华融合.md）
Build-DkmDriver (Join-Path $Root 'CODE\DKM\gzip\gzip.c') (Join-Path $EspDir 'driver\misc\gzip.drv')
Build-DkmDriver (Join-Path $Root 'CODE\DKM\fw\fw.c')     (Join-Path $EspDir 'driver\net\fw.drv')
Build-DkmDriver (Join-Path $Root 'CODE\DKM\cron\cron.c') (Join-Path $EspDir 'driver\misc\cron.drv')

Write-Host '[build] Building DKM storage drivers...'
Build-DkmDriver (Join-Path $Root 'CODE\DKM\ahci\ahci.c') (Join-Path $EspDir 'driver\block\ahci.drv')
Build-DkmDriver (Join-Path $Root 'CODE\DKM\nvme\nvme.c') (Join-Path $EspDir 'driver\block\nvme.drv')
Build-DkmDriver (Join-Path $Root 'CODE\DKM\ehci\ehci.c') (Join-Path $EspDir 'driver\block\ehci.drv')
Build-DkmDriver (Join-Path $Root 'CODE\DKM\xhci\xhci.c') (Join-Path $EspDir 'driver\block\xhci.drv')

# stage2: filesystem — bootfs 挂 boot module，vfs 汇总，fat32 只读 FAT32，devfs 暴露 /dev。
Write-Host '[build] Building DKM filesystem drivers...'
Build-DkmDriver (Join-Path $Root 'CODE\DKM\bootfs\bootfs.c') (Join-Path $EspDir 'driver\fs\bootfs.drv')
Build-DkmDriver (Join-Path $Root 'CODE\DKM\vfs\vfs.c')       (Join-Path $EspDir 'driver\fs\vfs.drv')
Build-DkmDriver (Join-Path $Root 'CODE\DKM\fat32\fat32.c')   (Join-Path $EspDir 'driver\fs\fat32.drv')
Build-DkmDriver (Join-Path $Root 'CODE\DKM\ext4\ext4.c')     (Join-Path $EspDir 'driver\fs\ext4.drv')
Build-DkmDriver (Join-Path $Root 'CODE\DKM\devfs\devfs.c')   (Join-Path $EspDir 'driver\fs\devfs.drv')

Write-Host '[build] Building DKM network drivers...'
Build-DkmDriver (Join-Path $Root 'CODE\DKM\e1000\e1000.c') (Join-Path $EspDir 'driver\net\e1000.drv')
Build-DkmDriver (Join-Path $Root 'CODE\DKM\virtio_net\virtio_net.c') (Join-Path $EspDir 'driver\net\virtio_net.drv')
Build-DkmDriverMulti @((Join-Path $Root 'CODE\DKM\ath9k\ath9k.c'),
                       (Join-Path $Root 'CODE\DKM\ath9k\wpa2_crypto.c')) (Join-Path $EspDir 'driver\net\ath9k.drv')
Build-DkmDriver (Join-Path $Root 'CODE\DKM\mt7920\mt7920.c') (Join-Path $EspDir 'driver\net\mt7920.drv')
Build-DkmDriver (Join-Path $Root 'CODE\DKM\wlan\wlan.c') (Join-Path $EspDir 'driver\net\wlan.drv')

# stage3: input — ps2kbd 注册 IRQ1。
Write-Host '[build] Building DKM input drivers...'
Build-DkmDriver (Join-Path $Root 'CODE\DKM\ps2kbd\ps2kbd.c') (Join-Path $EspDir 'driver\input\ps2kbd.drv')
Build-DkmDriver (Join-Path $Root 'CODE\DKM\ps2mouse\ps2mouse.c') (Join-Path $EspDir 'driver\input\ps2mouse.drv')

# stage3: audio — Intel HDA 控制器 + 输出引脚 → srv.audio.play/stop/info。
# 母本 SYSTEMCOPY/OpenXJ380 driver/hda（Apache-2.0）。
Write-Host '[build] Building DKM audio driver...'
Build-DkmDriver (Join-Path $Root 'CODE\DKM\hda\hda.c') (Join-Path $EspDir 'driver\hda\hda.drv')

# netman：网络管理器，注册 srv.net.* 并把 lease 提供给会话层。
Build-DkmDriver (Join-Path $Root 'CODE\DKM\netman\netman.c') (Join-Path $EspDir 'driver\net\netman.drv')

# ---------- stage4：会话与应用模块 ----------
# driver_init 只注册服务，实际运行经 srv.<name>.run 由 session.drv 拉起。
Write-Host '[build] Building DKM session drivers...'
Build-DkmDriver (Join-Path $Root 'CODE\DKM\shell\shell.c') (Join-Path $EspDir 'driver\session\shell.drv')
Build-DkmDriverMulti @(
    (Join-Path $Root 'CODE\DKM\firstinit\firstinit.c'),
    (Join-Path $Root 'CODE\DKM\security\sec_core.c')
) (Join-Path $EspDir 'driver\session\firstinit.drv')
Build-DkmDriverMulti @(
    (Join-Path $Root 'CODE\DKM\login\login.c'),
    (Join-Path $Root 'CODE\DKM\security\sec_core.c')
) (Join-Path $EspDir 'driver\session\login.drv')

Write-Host '[build] Building DKM desktop driver (multi-TU)...'
Build-DkmDriverMulti @(
    (Join-Path $Root 'CODE\desktop\appreg.c'),
    (Join-Path $Root 'CODE\desktop\aqua_draw.c'),
    (Join-Path $Root 'CODE\desktop\apps_builtin.c'),
    (Join-Path $Root 'CODE\desktop\ascii_font.c'),
    (Join-Path $Root 'CODE\desktop\blit.c'),
    (Join-Path $Root 'CODE\desktop\compositor.c'),
    (Join-Path $Root 'CODE\desktop\dock.c'),
    (Join-Path $Root 'CODE\desktop\f32io.c'),
    (Join-Path $Root 'CODE\desktop\files.c'),
    (Join-Path $Root 'CODE\desktop\glass.c'),
    (Join-Path $Root 'CODE\desktop\guest_banner.c'),
    (Join-Path $Root 'CODE\desktop\input.c'),
    (Join-Path $Root 'CODE\desktop\launcher.c'),
    (Join-Path $Root 'CODE\desktop\launchpad.c'),
    (Join-Path $Root 'CODE\desktop\lxc.c'),
    (Join-Path $Root 'CODE\desktop\main.c'),
    (Join-Path $Root 'CODE\desktop\menubar.c'),
    (Join-Path $Root 'CODE\desktop\motion.c'),
    (Join-Path $Root 'CODE\desktop\pages.c'),
    (Join-Path $Root 'CODE\desktop\shell.c'),
    (Join-Path $Root 'CODE\desktop\taskbar.c'),
    (Join-Path $Root 'CODE\desktop\textures.c'),
    (Join-Path $Root 'CODE\desktop\wallpaper.c'),
    (Join-Path $Root 'CODE\desktop\wallpaper_data.c'),
    (Join-Path $Root 'CODE\desktop\wm.c'),
    (Join-Path $Root 'CODE\desktop\zhfont.c'),
    (Join-Path $Root 'CODE\desktop\voxel3d.c'),
    (Join-Path $Root 'CODE\desktop\mcpack.c')
) (Join-Path $EspDir 'driver\session\desktop.drv')

# P4f: cmd（PE/EXE 兼容层前端）单源，用 Multi 版以获得 UTSM include 路径
Build-DkmDriverMulti @((Join-Path $Root 'CODE\cmd\main.c')) (Join-Path $EspDir 'driver\session\cmd.drv')
# P5: session（会话排序器，DSK 退役后的编排者）
Build-DkmDriverMulti @(
    (Join-Path $Root 'CODE\DKM\session\session.c'),
    (Join-Path $Root 'CODE\DKM\security\sec_core.c')
) (Join-Path $EspDir 'driver\session\session.drv')

# ---------- ZTS 子系统（热更新 / 动态算法） ----------
Write-Host '[build] Building ZTS subsystem driver...'
Build-DkmDriverMulti @(
    (Join-Path $Root 'CODE\DKM\zts\zts_api.c'),
    (Join-Path $Root 'CODE\DKM\zts\zts_elf.c'),
    (Join-Path $Root 'CODE\DKM\zts\zts_module.c'),
    (Join-Path $Root 'CODE\DKM\zts\zts_hotupdate.c'),
    (Join-Path $Root 'CODE\DKM\zts\zts_store.c'),
    (Join-Path $Root 'CODE\DKM\zts\zts_sign.c'),
    (Join-Path $Root 'CODE\DKM\zts\security_bus.c'),
    (Join-Path $Root 'CODE\DKM\security\sec_core.c'),
    (Join-Path $Root 'CODE\DKM\security\audit_ring.c'),
    (Join-Path $Root 'CODE\DKM\zts\zts_selftest.c'),
    (Join-Path $Root 'CODE\DKM\zts\zts_main.c')) (Join-Path $EspDir 'driver\misc\zts.drv')

# ---------- 驱动 SHA-256 清单（必须在全部 .drv 构建完成后生成） ----------
# 这不是数字签名：清单和 FUCK 都在可写 ESP 上，只能证明构建一致性/损坏，
# 不能防离线篡改。内核在 driver_init 前按 manifest path 校验原始 ELF。
$hashPython = Find-Python
if (-not $hashPython) { throw 'Python is required to generate DRIVER.SHA' }
& $hashPython (Join-Path $Root 'tools\build\driver_hashes.py') $EspDir
if ($LASTEXITCODE -ne 0) { throw "DRIVER.SHA generation failed ($LASTEXITCODE)" }

# 示例模块：v1 自动加载；v2 同 UUID/同名，用于 zts update 热替换演示。
Write-Host '[build] Building ZTS sample modules...'
$ZtsSrcDir = Join-Path $Root 'CODE\zts\modules'
$ZtsOutDir = Join-Path $EspDir 'zts'
if (-not (Test-Path $ZtsOutDir)) { New-Item -ItemType Directory -Force -Path $ZtsOutDir | Out-Null }
Build-ZtsModule (Join-Path $ZtsSrcDir 'example_module.c') (Join-Path $ZtsOutDir '0x00000001.zts') `
    'example' '00112233445566778899aabbccddeeff' 'ZTS example v1' 1 0 0 9
Build-ZtsModule (Join-Path $ZtsSrcDir 'example_module_v2.c') (Join-Path $ZtsOutDir '0x00000002.zts') `
    'example' '00112233445566778899aabbccddeeff' 'ZTS example v2 (hotupdate target)' 2 0 0 9
Build-ZtsModule (Join-Path $ZtsSrcDir 'save_module.c') (Join-Path $ZtsOutDir '0x00000003.zts') `
    'save' 'd4b7f6a239c14e8a9f652b7c1d5e8a03' 'Security baseline, audit and recovery snapshots' `
    1 0 0 2 @((Join-Path $Root 'CODE\DKM\security\sec_core.c'))

# ---------- ZT5 guest 载荷 ----------
# 内核用 CODE/ZT5 里的预构建 knl.bin；用户程序/配置作为 boot module 预加载，
# cmdline "zt5:<guest 内路径>"，引导器按 /boot/zt5/** 读取。
$Zt5Src = Join-Path $Root 'CODE\ZT5\SYSTEM'
$Zt5Out = Join-Path $EspDir 'boot\zt5'
if (Test-Path (Join-Path $Zt5Src 'system\knl.bin')) {
    Write-Host '[build] Installing ZT5 guest payload...'
    if (-not (Test-Path $Zt5Out)) { New-Item -ItemType Directory -Force -Path $Zt5Out | Out-Null }
    Copy-Item -LiteralPath (Join-Path $Zt5Src 'system\knl.bin') -Destination (Join-Path $EspDir 'boot\zt5.krl') -Force
    $zt5Map = @(
        @{ Src = 'prgm\sys\init';               Dst = 'prgm\sys\init' },
        @{ Src = 'prgm\sys\desk';               Dst = 'prgm\sys\desk' },
        @{ Src = 'prgm\sys\zrdemage';           Dst = 'prgm\sys\zrdemage' },
        @{ Src = 'prgm\sys\zinstall';           Dst = 'prgm\sys\zinstall' },
        @{ Src = 'prgm\shell';                  Dst = 'prgm\shell' },
        @{ Src = 'prgm\windowprogram\fm';       Dst = 'prgm\windowprogram\fm' },
        @{ Src = 'prgm\windowprogram\zinstall'; Dst = 'prgm\windowprogram\zinstall' },
        @{ Src = 'system\zratro.conf';          Dst = 'system\zratro.conf' }
    )
    foreach ($e in $zt5Map) {
        $sp = Join-Path $Zt5Src $e.Src
        if (-not (Test-Path $sp)) { continue }
        $dp = Join-Path $Zt5Out $e.Dst
        $dd = Split-Path -Parent $dp
        if (-not (Test-Path $dd)) { New-Item -ItemType Directory -Force -Path $dd | Out-Null }
        Copy-Item -LiteralPath $sp -Destination $dp -Force
    }
    Write-Host "[build] ZT5 guest payload: $Zt5Out"
} else {
    Write-Host '[build] WARNING: CODE/ZT5/SYSTEM/system/knl.bin missing; ZT5 guest disabled'
}

# ---------- EFI 引导器 ----------
# CODE/boot/main.c -> SYSTEM/ESP/EFI/BOOT/BOOTX64.EFI（替代 Limine 的直接装载器）。
Write-Host '[build] Building EFI bootloader (BOOTX64.EFI)...'
Build-EfiBootStub

Write-Host "[build] Output: $Output"
Write-Host "[build] Variant: $Variant"

# Remove legacy single-image to avoid confusion
$LegacyImg = Join-Path $IsoDir 'deshab.img'
if (Test-Path $LegacyImg) {
    Remove-Item -LiteralPath $LegacyImg -Force
    Write-Host "[build] Removed legacy image: $LegacyImg"
}

Prepare-WindowsGuestPayload

Write-Host '[build] Packaging SYSTEM to GPT images (p1 FAT32 ESP + p2 ext4 DATA + p3 NTFS WIN)...'
if ($Variant -in @('dev','both','all')) {
    Write-Host '[build] === Building DEV image (QEMU test, dev_mode=1, debug on, panic=strict) ==='
    Build-ImageVariant 'dev' $DevImagePath
    Write-Host "[build] DEV image done: $DevImagePath"
}
if ($Variant -in @('release','both','all')) {
    Write-Host '[build] === Building RELEASE image (real hardware, dev_mode=0, debug off, panic=strict) ==='
    Build-ImageVariant 'release' $ReleaseImagePath
    Write-Host "[build] RELEASE image done: $ReleaseImagePath"
}
if ($Variant -in @('realtest')) {
    Write-Host '[build] === Building REALTEST image (real hardware, release options, panic=strict) ==='
    Build-ImageVariant 'realtest' $RealtestImagePath
    Write-Host "[build] REALTEST image done: $RealtestImagePath"
}
if ($Variant -in @('ne','all')) {
    Write-Host '[build] === Building NE image (real hardware, release options, panic=fallback) ==='
    Build-ImageVariant 'ne' $NeImagePath
    Write-Host "[build] NE image done: $NeImagePath"
}
# Restore SYSTEM to dev config (dev is the primary development target)
if ($Variant -in @('both','all')) {
    Write-Host '[build] Restoring SYSTEM to dev config for development...'
    Build-ImageVariant 'dev' $null
}

# Sidecar AHCI test disk only. Not one of the ISO/*.img system images.
Write-Host '[build] Rebuilding SATA FAT32 sidecar (.build_tmp/sata_fat32_dsk.img, not ISO/*.img)...'
$BuildTmp = Join-Path $Root '.build_tmp'
$WindowsWorkDir = Join-Path $BuildTmp 'windows'
$WindowsPayloadDir = Join-Path $SystemDir 'windows'
$WindowsPreparedWim = Join-Path $WindowsPayloadDir 'deshab-windows.wim'
$WindowsBootCapsule = Join-Path $EspDir 'boot\windows-esp'
$WindowsVmBootDir = Join-Path $EspDir 'boot\windows-vm'
$SidecarSh = Join-Path $Root 'CODE\linux\make_sata_sidecar.sh'
$SidecarImg = Join-Path $BuildTmp 'sata_fat32_dsk.img'
if ((Test-Path $SidecarSh) -and (Get-Command wsl -ErrorAction SilentlyContinue)) {
    $wslSh = ConvertTo-WslUnixPath $SidecarSh
    $wslSys = ConvertTo-WslUnixPath $SystemDir
    $wslImg = ConvertTo-WslUnixPath $SidecarImg
    & wsl -u root -- bash $wslSh $wslSys $wslImg
    if ($LASTEXITCODE -ne 0) {
        Write-Host "[build] WARNING: sidecar rebuild failed ($LASTEXITCODE), keeping old image"
    } else {
        Write-Host "[build] SATA IMG: $SidecarImg"
    }
} else {
    Write-Host '[build] WARNING: make_sata_sidecar.sh/WSL unavailable, SATA image not rebuilt'
}

# NVMe 测试盘镜像 (64MB, LBA0 带 DESHABNVME0 签名, 用于验证 NVMe block 数据路径)
$NvmeImg = Join-Path $BuildTmp 'nvme_test.img'
if (-not (Test-Path $NvmeImg)) {
    Write-Host '[build] Creating NVMe test disk image...'
    $nfs = [System.IO.File]::Open($NvmeImg, [System.IO.FileMode]::Create, [System.IO.FileAccess]::ReadWrite, [System.IO.FileShare]::None)
    try {
        $nfs.SetLength(64MB)
        $sigSector = [byte[]]::new(512)
        $sigText = [System.Text.Encoding]::ASCII.GetBytes('DESHABNVME0')
        for ($i = 0; $i -lt 512; $i++) { $sigSector[$i] = $sigText[$i % $sigText.Length] }
        Write-At $nfs 0 $sigSector
    }
    finally {
        $nfs.Close()
    }
    Write-Host "[build] NVMe IMG: $NvmeImg"
}

# USB xHCI test disk image (64MB, for USB Mass Storage driver testing)
$UsbImg = Join-Path $BuildTmp 'usb_test.img'
if (-not (Test-Path $UsbImg)) {
    Write-Host '[build] Creating USB test disk image...'
    $ufs = [System.IO.File]::Open($UsbImg, [System.IO.FileMode]::Create, [System.IO.FileAccess]::ReadWrite, [System.IO.FileShare]::None)
    try {
        $ufs.SetLength(64MB)
        $sigSector = [byte[]]::new(512)
        $sigText = [System.Text.Encoding]::ASCII.GetBytes('DESHABUSB00')
        for ($i = 0; $i -lt 512; $i++) { $sigSector[$i] = $sigText[$i % $sigText.Length] }
        Write-At $ufs 0 $sigSector
    }
    finally {
        $ufs.Close()
    }
    Write-Host "[build] USB IMG: $UsbImg"
}

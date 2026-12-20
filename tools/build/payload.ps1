$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$workspace = Split-Path -Parent $root
$clang = Join-Path $workspace 'toolchain/llvm/bin/clang.exe'
$linker = Join-Path $workspace 'toolchain/llvm/bin/ld.lld.exe'
$strip = Join-Path $workspace 'toolchain/llvm/bin/llvm-strip.exe'
$build = Join-Path $root 'build/bta-app'
New-Item -ItemType Directory -Force -Path $build | Out-Null
$verMatch = [regex]::Match((Get-Content -Raw (Join-Path $root 'src/common/version.h')), '#define\s+BTA_VERSION\s+"([^"]+)"')
if (-not $verMatch.Success) { throw 'Could not parse BTA_VERSION from src/common/version.h' }
$ver = $verMatch.Groups[1].Value
$htmlText = [IO.File]::ReadAllText((Join-Path $root 'src/payload/web.html'), [Text.Encoding]::UTF8).Replace('__BTA_VERSION__', $ver)
$html = [Text.Encoding]::UTF8.GetBytes($htmlText)
$array = ($html | ForEach-Object { $_.ToString() }) -join ','
[IO.File]::WriteAllText((Join-Path $build 'web_page.h'), "static const char web_page[] = {$array,0};")
python (Join-Path $root 'src/assets/generate.py') --notification-icon-header (Join-Path $build 'notification_icon.h')
if ($LASTEXITCODE) { throw 'Notification icon generation failed' }
$flags = @('--target=x86_64-pc-freebsd12-elf','-O2','-fPIE','-ffreestanding','-fno-builtin','-fno-stack-protector','-mno-red-zone','-fno-asynchronous-unwind-tables','-Wall','-Wextra','-Werror','-I', $build)
$objects = @()
foreach ($name in @('launcher','worker','diag','update')) {
    $obj = Join-Path $build "$name.o"
    & $clang @flags -c (Join-Path $root "src/payload/$name.c") -o $obj
    if ($LASTEXITCODE) { throw "Compile failed: $name" }
    $objects += $obj
}
foreach ($item in ,@('bt_accept_patch','bta_apply_patch')) {
    $obj = Join-Path $build "$($item[0]).o"
    & $clang @flags -mgeneral-regs-only "-D_start=$($item[1])" -c (Join-Path $root "src/payload/kernel/$($item[0]).c") -o $obj
    if ($LASTEXITCODE) { throw "Compile failed: $($item[0])" }
    $objects += $obj
}
$obj = Join-Path $build 'kresolve.o'
& $clang @flags -mgeneral-regs-only -c (Join-Path $root 'src/payload/kernel/kresolve.c') -o $obj
if ($LASTEXITCODE) { throw 'Compile failed: kresolve' }
$objects += $obj
$obj = Join-Path $build 'bt_devices.o'
& $clang @flags -mgeneral-regs-only -c (Join-Path $root 'src/payload/kernel/bt_devices.c') -o $obj
if ($LASTEXITCODE) { throw 'Compile failed: bt_devices' }
$objects += $obj
$script = Join-Path $root 'src/payload/payload.ld'
& $linker -T $script @objects -o (Join-Path $build 'BTA-Audio.debug.elf')
if ($LASTEXITCODE) { throw 'ELF link failed' }
& $linker --oformat=binary -T $script @objects -o (Join-Path $root "build/BTAudio4-$ver.bin")
if ($LASTEXITCODE) { throw 'Binary link failed' }
$pieElf = Join-Path $build 'BTA-Audio.pie.elf'
& $linker -pie --no-dynamic-linker -z max-page-size=0x4000 -z common-page-size=0x4000 -T $script @objects -o $pieElf
if ($LASTEXITCODE) { throw 'PIE ELF link failed' }
& $strip --strip-all -o (Join-Path $root "build/BTAudio4-$ver.elf") $pieElf
if ($LASTEXITCODE) { throw 'llvm-strip failed' }
Write-Output "Built build/BTAudio4-$ver.bin and build/BTAudio4-$ver.elf"

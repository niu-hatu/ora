#Requires -Version 5.1
if ($args.Count) { throw "Usage: powershell.exe -NoProfile -File tools/build-ora.ps1" }

$ErrorActionPreference = 'Stop'

function Invoke-OraTool([string]$Tool, [string[]]$ToolArgs) {
    & $Tool @ToolArgs
    if ($LASTEXITCODE -ne 0) {
        throw "$Tool failed with exit code $LASTEXITCODE"
    }
}

function New-OraMessageKeys($Package, [string]$Directory) {
    $header = @('#pragma once', '#include <stdint.h>')
    $source = @('#include "message_keys.auto.h"')
    $id = 10000
    foreach ($key in $Package.pebble.messageKeys) {
        if ($key -cnotmatch '^[A-Za-z0-9_]+$') { throw "Invalid message key: $key" }
        $header += "extern uint32_t MESSAGE_KEY_$key;"
        $source += "uint32_t MESSAGE_KEY_$key = $id;"
        $id++
    }
    Set-Content -LiteralPath (Join-Path $Directory 'message_keys.auto.h') -Value $header -Encoding ASCII
    Set-Content -LiteralPath (Join-Path $Directory 'message_keys.auto.c') -Value $source -Encoding ASCII
}

function ConvertTo-CString([string]$Text) {
    # Fixed-width octal escapes preserve UTF-8 bytes without C escape ambiguity.
    '"' + (([Text.Encoding]::UTF8.GetBytes($Text) | ForEach-Object {
        '\' + [Convert]::ToString([int]$_, 8).PadLeft(3, '0')
    }) -join '') + '"'
}

function New-OraAppInfo($Package, [string]$Directory) {
    # SDK 4.44 common/tools/generate_appinfo.py:24-159; metadata is injected later.
    if ($Package.version -notmatch '^(\d+)\.(\d+)(?:\.|$)' -or
        [int]$Matches[1] -gt 255 -or [int]$Matches[2] -gt 255) {
        throw 'Package version must begin with major and minor bytes.'
    }
    $major = [int]$Matches[1]
    $minor = [int]$Matches[2]
    # Guid.ToByteArray() mixes endianness; canonical text is already in network order.
    $uuid = [guid]::Parse($Package.pebble.uuid).ToString('N')
    $uuidBytes = ((0..15 | ForEach-Object { '0x' + $uuid.Substring(2 * $_, 2) }) -join ', ')
    $flags = 'ORA_PROCESS_PLATFORM'
    if ($Package.pebble.watchapp.watchface) { $flags += ' | PROCESS_INFO_WATCH_FACE' }
    $icon = 0
    $resourceHeader = @('#pragma once', '#define DEFAULT_MENU_ICON 0')
    $resourceId = 0
    foreach ($resource in $Package.pebble.resources.media) {
        $resourceId++
        $resourceHeader += "#define RESOURCE_ID_$($resource.name) $resourceId"
        if ($resource.menuIcon) { $icon = $resourceId }
    }
    $resourceDirectory = Join-Path $Directory 'src'
    [IO.Directory]::CreateDirectory($resourceDirectory) | Out-Null
    Set-Content -LiteralPath (Join-Path $resourceDirectory 'resource_ids.auto.h') -Value $resourceHeader -Encoding ASCII
    $name = ConvertTo-CString $Package.pebble.displayName
    $company = ConvertTo-CString $Package.author
    $source = @"
#include "pebble_process_info.h"

const PebbleProcessInfo __pbl_app_info __attribute__((__section__(".pbl_header"), __used__)) = {
  .header = "PBLAPP",
  .struct_version = { PROCESS_INFO_CURRENT_STRUCT_VERSION_MAJOR, PROCESS_INFO_CURRENT_STRUCT_VERSION_MINOR },
  .sdk_version = { PROCESS_INFO_CURRENT_SDK_VERSION_MAJOR, PROCESS_INFO_CURRENT_SDK_VERSION_MINOR },
  .process_version = { $major, $minor },
  .load_size = 0xb6b6,
  .offset = 0xb6b6b6b6,
  .crc = 0xb6b6b6b6,
  .name = $name,
  .company = $company,
  .icon_resource_id = $icon,
  .sym_table_addr = 0xA7A7A7A7,
  .flags = $flags,
  .num_reloc_entries = 0xdeadcafe,
  .uuid = { $uuidBytes },
  .virtual_size = 0xb6b6
};
"@
    Set-Content -LiteralPath (Join-Path $Directory 'appinfo.auto.c') -Value $source -Encoding ASCII
}

$root = Split-Path -Parent $PSScriptRoot
$buildRoot = Join-Path $root 'build'
$lock = Get-Content -LiteralPath (Join-Path $root 'sdk.lock.json') -Raw | ConvertFrom-Json
$lockedPlatforms = @($lock.platforms)
if ($lock.sdk.release -ne '4.44' -or $lockedPlatforms.Count -ne 2 -or
    $lockedPlatforms[0] -cne 'gabbro' -or $lockedPlatforms[1] -cne 'emery') {
    throw 'This build supports only the pinned SDK 4.44 gabbro and emery slices.'
}
$sdk = Join-Path $root "sdk/$($lock.sdk.release)/pebble"
$package = Get-Content -LiteralPath (Join-Path $root 'app/package.json') -Raw -Encoding UTF8 | ConvertFrom-Json
$pebble = $package.pebble
$platforms = @($pebble.targetPlatforms)
if ($platforms.Count -ne 2 -or $platforms[0] -cne $lockedPlatforms[0] -or
    $platforms[1] -cne $lockedPlatforms[1] -or
    $pebble.projectType -cne "native" -or $pebble.manifestVersion -ne 2 -or
    $pebble.enableMultiJS -isnot [bool] -or $pebble.enableMultiJS -or
    $pebble.configPage -cne "config.html" -or $pebble.displayName -cne "Ora") {
    throw "Expected native single-JS Ora, manifest v2, gabbro and emery, and config.html."
}
if ($package.version -cnotmatch "\A[0-9]{1,3}\.[0-9]{1,3}\.[0-9]{1,3}\z" -or
    ($package.version.Split(".") | Where-Object { [int]$_ -gt 255 })) {
    throw "Package version must have three numeric byte components."
}
$item = Get-Item -LiteralPath $buildRoot -Force -ErrorAction SilentlyContinue
if ($item -and (!$item.PSIsContainer -or ($item.LinkType -in @('Junction', 'SymbolicLink')))) {
    throw "Not a regular directory: $buildRoot"
}
$outputPath = Join-Path $buildRoot "Ora-$($package.version)-time2-beta.pbw"
if (Get-Item -LiteralPath $outputPath -Force -ErrorAction SilentlyContinue) {
    throw "Output already exists: $outputPath"
}
$stagePath = Join-Path $buildRoot ("ora-" + [guid]::NewGuid().ToString("N"))
if (Get-Item -LiteralPath $stagePath -Force -ErrorAction SilentlyContinue) { throw "Stage already exists." }
[IO.Directory]::CreateDirectory($stagePath) | Out-Null
try {
New-OraMessageKeys $package $stagePath
New-OraAppInfo $package $stagePath

# SDK 4.44 common/pebble_app.ld.template:7,37 and libpebble.a(entry.o).
# The SDK startup requires array boundary symbols even for C-only applications.
$initArrays = @'
        . = ALIGN(4);
        PROVIDE_HIDDEN(__preinit_array_start = .);
        KEEP(*(.preinit_array))
        PROVIDE_HIDDEN(__preinit_array_end = .);
        PROVIDE_HIDDEN(__init_array_start = .);
        KEEP(*(SORT_BY_INIT_PRIORITY(.init_array.*)))
        KEEP(*(.init_array))
        PROVIDE_HIDDEN(__init_array_end = .);
        PROVIDE_HIDDEN(__fini_array_start = .);
        KEEP(*(SORT_BY_INIT_PRIORITY(.fini_array.*)))
        KEEP(*(.fini_array))
        PROVIDE_HIDDEN(__fini_array_end = .);
'@
$linker = Join-Path $stagePath 'pebble_app.ld.auto'
$template = Get-Content -LiteralPath (Join-Path $sdk 'common/pebble_app.ld.template') -Raw
Set-Content -LiteralPath $linker -Value ($template.Replace('@MAX_APP_MEMORY_SIZE@', '131072').Replace('@INIT_ARRAYS@', $initArrays)) -Encoding ASCII

function Get-OraCrc([byte[]]$Bytes, [int]$Offset = 0) {
    # SDK 4.44 common/tools/stm32_crc.py:27-45.
    [uint32]$crc = [uint32]::MaxValue
    for ($i = $Offset; $i -lt $Bytes.Length; $i += 4) {
        $remaining = $Bytes.Length - $i
        for ($j = 0; $j -lt 4; $j++) {
            $b = if ($remaining -ge 4) { $Bytes[$i + 3 - $j] }
                 elseif ($j -ge 4 - $remaining) { $Bytes[$i + $j - (4 - $remaining)] }
                 else { 0 }
            $crc = $crc -bxor ([uint32]$b -shl 24)
            for ($bit = 0; $bit -lt 8; $bit++) {
                $high = $crc -shr 31
                $crc = $crc -shl 1
                if ($high) { $crc = $crc -bxor 0x04C11DB7 }
            }
        }
    }
    $crc
}

$media = @($package.pebble.resources.media)
if ($media.Count -ne 1 -or $media[0].type -ne 'bitmap' -or !$media[0].menuIcon -or
    $media[0].file -cne 'icon.png') { throw 'Expected one bitmap menu icon: icon.png.' }
Add-Type -AssemblyName System.Drawing
$bitmap = [Drawing.Bitmap]::new((Join-Path $root 'app/icon.png'))
try {
    if ($bitmap.Width -ne 25 -or $bitmap.Height -ne 25) { throw 'Expected a 25x25 menu icon.' }
    # PBI: stride, flags (8-bit and version 1), four reserved bytes, width, height.
    $pbi = [byte[]]::new(12 + 25 * 25)
    $pbi[0], $pbi[2], $pbi[3], $pbi[8], $pbi[10] = 25, 2, 16, 25, 25
    $pixelOffset = 12
    for ($y = 0; $y -lt 25; $y++) {
        for ($x = 0; $x -lt 25; $x++) {
            $pixel = $bitmap.GetPixel($x, $y)
            $packed = 0
            foreach ($channel in @($pixel.A, $pixel.R, $pixel.G, $pixel.B)) {
                $packed = ($packed -shl 2) -bor [int][Math]::Floor(($channel + 42) / 85)
            }
            $pbi[$pixelOffset++] = $packed
        }
    }
} finally { $bitmap.Dispose() }

if ((Get-OraCrc ([Text.Encoding]::ASCII.GetBytes('123456789'))) -ne [Convert]::ToUInt32('AFF19057', 16)) {
    throw 'STM32 CRC self-test failed.'
}
# SDK 4.44 common/tools/pbpack.py:12-24, 50-83, 215-225.
$resourceCrc = Get-OraCrc $pbi
$payloadOffset = 12 + 256 * 16
$pack = [byte[]]::new($payloadOffset + $pbi.Length)
$pack[0] = $pack[12] = 1
[BitConverter]::GetBytes([uint32]$resourceCrc).CopyTo($pack, 4)
[BitConverter]::GetBytes([uint32]$pbi.Length).CopyTo($pack, 20)
[BitConverter]::GetBytes([uint32]$resourceCrc).CopyTo($pack, 24)
$pbi.CopyTo($pack, $payloadOffset)

$js = [IO.File]::ReadAllBytes((Join-Path $root 'app/src/pkjs/index.js'))
if ([Text.Encoding]::UTF8.GetString($js).Contains('__PBX_GEMINI_KEY__')) {
    throw 'PKJS contains the legacy build-key placeholder.'
}
$config = [IO.File]::ReadAllBytes((Join-Path $root 'app/config.html'))
$listIcon = [IO.File]::ReadAllBytes((Join-Path $root 'app/icon_hd.png'))
$iconStream = [IO.MemoryStream]::new($listIcon)
try {
    $iconImage = [Drawing.Image]::FromStream($iconStream)
    try {
        if (!$iconImage.RawFormat.Equals([Drawing.Imaging.ImageFormat]::Png) -or
            $iconImage.Width -ne 128 -or $iconImage.Height -ne 128) {
            throw 'Expected a 128x128 PNG locker icon.'
        }
    } finally { $iconImage.Dispose() }
} finally { $iconStream.Dispose() }

$appInfo = [ordered]@{}
foreach ($property in $pebble.PSObject.Properties) { $appInfo[$property.Name] = $property.Value }
$appInfo.name = $package.name
$appInfo.shortName = $appInfo.longName = $pebble.displayName
$appInfo.companyName = $package.author
$appInfo.versionLabel = $package.version
$appInfo.capabilities = @()
$keyMap = [ordered]@{}
foreach ($key in $pebble.messageKeys) { $keyMap.Add($key, 10000 + $keyMap.Count) }
$appInfo.messageKeys = $appInfo.appKeys = $keyMap
$appInfo.images = @{ list = 'data:image/png;base64,' + [Convert]::ToBase64String($listIcon); listTintable = $false }

$entries = [ordered]@{
    'appinfo.json' = [Text.Encoding]::UTF8.GetBytes((ConvertTo-Json -InputObject $appInfo -Depth 20))
    'pebble-js-app.js' = $js
    'config.html' = $config
}
# SDK 4.44 common/tools/pebble_sdk_platform.py:133,211.
$platformDefines = @{
    gabbro = @('-DPBL_PLATFORM_GABBRO', '-DPBL_COLOR', '-DPBL_ROUND', '-DPBL_MICROPHONE',
        '-DPBL_HEALTH', '-DPBL_COMPASS', '-DPBL_TOUCH', '-DPBL_DISPLAY_WIDTH=260', '-DPBL_DISPLAY_HEIGHT=260')
    emery = @('-DPBL_PLATFORM_EMERY', '-DPBL_COLOR', '-DPBL_RECT', '-DPBL_MICROPHONE',
        '-DPBL_SMARTSTRAP', '-DPBL_HEALTH', '-DPBL_SMARTSTRAP_POWER', '-DPBL_COMPASS', '-DPBL_TOUCH',
        '-DPBL_RGB_BACKLIGHT', '-DPBL_SPEAKER', '-DPBL_DISPLAY_WIDTH=200', '-DPBL_DISPLAY_HEIGHT=228')
}
if ($pack.Length -ne 4745) { throw 'Unexpected resource pack length.' }
$packCrc = Get-OraCrc $pack
$timestamp = [uint32][DateTimeOffset]::UtcNow.ToUnixTimeSeconds()
foreach ($platform in $platforms) {
    $targetPath = Join-Path $stagePath $platform
    [IO.Directory]::CreateDirectory($targetPath) | Out-Null

    $arch = @('-mcpu=cortex-m3', '-mthumb')
    $cflags = $arch + @(
        '-std=c99', '-Os', '-ffunction-sections', '-fdata-sections', '-fPIE', '-fcommon',
        '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-DRELEASE', '-DPBL_SDK_3',
        '-D_TIME_H_', '-Dtime_t=long', "-DORA_PROCESS_PLATFORM=PROCESS_INFO_PLATFORM_$($platform.ToUpperInvariant())",
        '-I', (Join-Path $sdk "$platform/include"), '-I', (Join-Path $sdk 'common/include'), '-I', $stagePath
    ) + $platformDefines[$platform]
    $objects = foreach ($source in @((Join-Path $root 'app/src/c/main.c'),
            (Join-Path $stagePath 'appinfo.auto.c'), (Join-Path $stagePath 'message_keys.auto.c'))) {
        $object = Join-Path $targetPath ([IO.Path]::GetFileNameWithoutExtension($source) + '.o')
        Invoke-OraTool 'arm-none-eabi-gcc' ($cflags + @('-c', $source, '-o', $object)) | Out-Host
        $object
    }
    $elf = Join-Path $targetPath 'ora.elf'
    Invoke-OraTool 'arm-none-eabi-gcc' ($arch + @('-fPIE', '-Os', '-nostartfiles',
        '-Wl,--gc-sections,--emit-relocs,--build-id=sha1', '-T', $linker, '-o', $elf) +
        $objects + @('-L', (Join-Path $sdk "$platform/lib"), '-lpebble', '-lm'))
    Invoke-OraTool 'arm-none-eabi-objcopy' @('-O', 'binary', $elf, (Join-Path $targetPath 'ora.raw.bin'))

    # SDK 4.44 common/tools/inject_metadata.py:101-249.
    $symbols = @{}
    foreach ($line in (Invoke-OraTool 'arm-none-eabi-nm' @($elf))) {
        if ($line -match '^([0-9a-f]+)\s+\S\s+(main|pbl_process_entry|pbl_table_addr)$') {
            $symbols[$Matches[2]] = [Convert]::ToUInt32($Matches[1], 16)
        }
    }
    if (!$symbols.ContainsKey('main') -or !$symbols.ContainsKey('pbl_table_addr')) {
        throw 'Missing main or pbl_table_addr in linked app.'
    }
    $entry = $symbols['main']
    if ($symbols.ContainsKey('pbl_process_entry')) { $entry = $symbols['pbl_process_entry'] }
    $sections = @{}
    foreach ($line in (Invoke-OraTool 'arm-none-eabi-readelf' @('-SW', $elf))) {
        if ($line -match '^\s*\[\s*\d+\]\s+(\.bss|\.got)\s+\S+\s+([0-9a-f]+)\s+[0-9a-f]+\s+([0-9a-f]+)\s') {
            $sections[$Matches[1]] = @([Convert]::ToUInt32($Matches[2], 16), [Convert]::ToUInt32($Matches[3], 16))
        }
    }
    if (!$sections.ContainsKey('.bss')) { throw 'Missing .bss in linked app.' }
    $virtualSize = $sections['.bss'][0] + $sections['.bss'][1]
    $inAppRelocs = $false
    $relocs = @(foreach ($line in (Invoke-OraTool 'arm-none-eabi-readelf' @('-rW', $elf))) {
        if ($line -match "^Relocation section '") {
            $inAppRelocs = $line -match "^Relocation section '\.rel\.(text|data)"
        } elseif ($inAppRelocs -and $line -match '^\s*([0-9a-f]+)\s+[0-9a-f]+\s+R_ARM_(ABS32|TARGET1)\s') {
            [Convert]::ToUInt32($Matches[1], 16)
        }
    })
    $raw = [IO.File]::ReadAllBytes((Join-Path $targetPath 'ora.raw.bin'))
    $loadSize = $raw.Length
    if ($sections.ContainsKey('.got')) {
        $gotAddress, $gotSize = $sections['.got']
        if (($gotAddress % 4) -or ($gotSize % 4) -or ($gotAddress + $gotSize -gt $loadSize)) {
            throw 'Invalid .got bounds in linked app.'
        }
        $relocs += @(for ($i = 0; $i -lt $gotSize; $i += 4) { $gotAddress + $i })
    }
    $imageSize = $loadSize + 4 * $relocs.Count
    if ($loadSize -lt 0x84 -or $imageSize -gt 131072 -or
        $virtualSize -lt $loadSize -or $virtualSize -gt 131072 -or
        [Text.Encoding]::ASCII.GetString($raw, 0, 6) -cne 'PBLAPP' -or
        $raw[8] -ne 16 -or $raw[9] -ne 1 -or $entry -lt 0x84 -or $entry -ge $loadSize -or
        $symbols['pbl_table_addr'] -ge $virtualSize -or [BitConverter]::ToUInt32($raw, 0x58) -ne 1) {
        throw "Invalid $platform 16.1 app header, addresses or sizes."
    }
    foreach ($reloc in $relocs) {
        if ($reloc -lt 0x84 -or $reloc -gt $loadSize - 4) { throw "Invalid relocation: $reloc" }
    }

    # SDK 4.44 common/tools/inject_metadata.py:18-39,272-358.
    [BitConverter]::GetBytes([uint16]($loadSize -band 0xffff)).CopyTo($raw, 0x0e)
    [BitConverter]::GetBytes([uint16]($virtualSize -band 0xffff)).CopyTo($raw, 0x80)
    $raw[0x82] = $loadSize -shr 16
    $raw[0x83] = $virtualSize -shr 16
    $appCrc = Get-OraCrc $raw 0x82
    $flags = [BitConverter]::ToUInt32($raw, 0x60) -bor 8
    [BitConverter]::GetBytes([uint32]$entry).CopyTo($raw, 0x10)
    [BitConverter]::GetBytes([uint32]$appCrc).CopyTo($raw, 0x14)
    [BitConverter]::GetBytes([uint32]$symbols['pbl_table_addr']).CopyTo($raw, 0x5c)
    [BitConverter]::GetBytes([uint32]$flags).CopyTo($raw, 0x60)
    [BitConverter]::GetBytes([uint32]$relocs.Count).CopyTo($raw, 0x64)
    [BitConverter]::GetBytes([uint32]$resourceCrc).CopyTo($raw, 0x78)
    [BitConverter]::GetBytes($timestamp).CopyTo($raw, 0x7c)
    $image = [byte[]]::new($imageSize)
    $raw.CopyTo($image, 0)
    $end = $loadSize
    foreach ($reloc in $relocs) {
        [BitConverter]::GetBytes([uint32]$reloc).CopyTo($image, $end)
        $end += 4
    }
    $imagePath = Join-Path $targetPath 'pebble-app.bin'
    [IO.File]::WriteAllBytes($imagePath, $image)
    if ((Get-Item -LiteralPath $imagePath).Length -ne $end) { throw 'Unexpected stage output length.' }

    # SDK 4.44 common/tools/mkbundle.py:45,114,208,281; CRC covers each complete blob.
    $manifest = @{
        manifestVersion = 2; generatedAt = $timestamp; generatedBy = ''; debug = @{}; type = 'application'
        application = @{
            timestamp = $timestamp; sdk_version = @{ major = 5; minor = 110 }
            name = 'pebble-app.bin'; size = $image.Length; crc = (Get-OraCrc $image)
        }
        resources = @{
            name = 'app_resources.pbpack'; timestamp = $timestamp; size = $pack.Length; crc = $packCrc
        }
    }
    $entries["$platform/pebble-app.bin"] = $image
    $entries["$platform/app_resources.pbpack"] = $pack
    $entries["$platform/manifest.json"] = [Text.Encoding]::UTF8.GetBytes((ConvertTo-Json -InputObject $manifest -Depth 8))
}
Add-Type -AssemblyName System.IO.Compression.FileSystem
$bundlePath = Join-Path $stagePath 'ora.pbw'
$zip = [IO.Compression.ZipFile]::Open($bundlePath, [IO.Compression.ZipArchiveMode]::Create)
try {
    foreach ($name in $entries.Keys) {
        $data = $entries[$name]
        $stream = $zip.CreateEntry($name).Open()
        try { $stream.Write($data, 0, $data.Length) } finally { $stream.Dispose() }
    }
} finally { $zip.Dispose() }
$zip = [IO.Compression.ZipFile]::OpenRead($bundlePath)
try {
    if ($zip.Entries.Count -ne (3 + 3 * $platforms.Count)) { throw 'Unexpected PBW entry count.' }
    foreach ($name in $entries.Keys) {
        $entry = $zip.GetEntry($name)
        if (!$entry -or $entry.Length -ne $entries[$name].Length) { throw "Invalid PBW entry: $name" }
    }
} finally { $zip.Dispose() }
$sha256 = [Security.Cryptography.SHA256]::Create()
try {
    $hash = [BitConverter]::ToString($sha256.ComputeHash([IO.File]::ReadAllBytes($bundlePath))).Replace("-", "")
} finally { $sha256.Dispose() }
[IO.File]::Move($bundlePath, $outputPath)
} finally {
    Remove-Item -LiteralPath $stagePath -Recurse -Force
}
Write-Output "$outputPath"
Write-Output "SHA256 $hash"

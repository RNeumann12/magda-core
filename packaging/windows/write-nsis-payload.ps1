param([Parameter(Mandatory)][string]$StageDir)

$ErrorActionPreference = 'Stop'
$stage = Get-Item -LiteralPath $StageDir
$root = $stage.FullName.TrimEnd('\')
$trees = @('lang', 'controllers', 'faustlibraries', 'faust_dsp', 'drumkits',
           'agents', 'presets', 'dawproject', 'models')

function Get-StagedFiles([IO.DirectoryInfo]$Directory) {
    foreach ($item in Get-ChildItem -LiteralPath $Directory.FullName -Force) {
        if ($item.Attributes -band [IO.FileAttributes]::ReparsePoint) {
            throw "Installer payload contains a reparse point: $($item.FullName)"
        }
        if ($item.PSIsContainer) { Get-StagedFiles $item } else { $item }
    }
}

$files = @()
foreach ($name in 'MAGDA.exe', 'mgd_doc_icon.ico') {
    $file = Get-Item -LiteralPath (Join-Path $root $name)
    if ($file.PSIsContainer) { throw "Expected a staged file: $name" }
    $files += $file
}
$scanner = Join-Path $root 'magda_plugin_scanner.exe'
if (Test-Path -LiteralPath $scanner -PathType Leaf) { $files += Get-Item -LiteralPath $scanner }
$dlls = @(Get-ChildItem -LiteralPath $root -Filter '*.dll' -File)
if (!$dlls) { throw 'No runtime DLLs in the installer stage.' }
$files += $dlls
foreach ($tree in $trees) {
    $directory = Get-Item -LiteralPath (Join-Path $root $tree)
    if (!$directory.PSIsContainer -or ($directory.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
        throw "Expected a staged directory: $tree"
    }
    $treeFiles = @(Get-StagedFiles $directory)
    if (!$treeFiles) { throw "No installer files in $tree." }
    $files += $treeFiles
}

$paths = @($files | ForEach-Object {
    if ($_.Attributes -band [IO.FileAttributes]::ReparsePoint) {
        throw "Installer payload contains a reparse point: $($_.FullName)"
    }
    $relative = $_.FullName.Substring($root.Length + 1)
    if ($relative -match '["$*?\p{Cc}]') { throw "Unsupported NSIS payload path: $relative" }
    $relative
} | Sort-Object)

$install = @('!macro InstallPayload')
$uninstall = @('!macro UninstallPayload')
$directories = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
$previous = $null
foreach ($path in $paths) {
    $directory = [IO.Path]::GetDirectoryName($path)
    if ($directory -cne $previous) {
        $target = if ($directory) { '\' + $directory } else { '' }
        $install += '  SetOutPath "$INSTDIR' + $target + '"'
        $previous = $directory
    }
    $install += '  File "${__FILEDIR__}\' + $path + '"'
    $uninstall += '  Delete "$INSTDIR\' + $path + '"'
    while ($directory -and $directories.Add($directory)) {
        $directory = [IO.Path]::GetDirectoryName($directory)
    }
}
foreach ($directory in $directories | Sort-Object { $_.Length } -Descending) {
    $uninstall += '  RMDir "$INSTDIR\' + $directory + '"'
}

$preamble = @('; Generated from the staged MAGDA payload.')
$bridge = Join-Path $root 'magda-mcp.exe'
if (Test-Path -LiteralPath $bridge -PathType Leaf) {
    if ((Get-Item -LiteralPath $bridge).Attributes -band [IO.FileAttributes]::ReparsePoint) {
        throw "Installer payload contains a reparse point: $bridge"
    }
    $preamble += '!define HasMcpBridge'
}
$lines = $preamble +
    $install + @('  SetOutPath "$INSTDIR"', '!macroend') + $uninstall + @('!macroend')
[IO.File]::WriteAllLines((Join-Path $root 'magda-payload.nsh'), [string[]]$lines,
                         [Text.UTF8Encoding]::new($true))

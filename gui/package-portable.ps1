param(
    [switch]$SkipBuild,
    [string]$PythonVersion = "3.13.5"
)

$ErrorActionPreference = "Stop"

$GuiDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$ParentDir = (Resolve-Path (Join-Path $GuiDir "..")).Path
if ((Test-Path (Join-Path $ParentDir "tools\pilot.py")) -and (Test-Path (Join-Path $ParentDir "requirements-camera.txt"))) {
    $VendorRoot = $ParentDir
} else {
    $RepoRoot = (Resolve-Path (Join-Path $GuiDir "..\..")).Path
    $VendorRoot = Join-Path $RepoRoot "_vendor\Himpq-Pilot"
}
$CacheDir = Join-Path $GuiDir ".cache"
$DistRoot = Join-Path $GuiDir "dist-portable"
$OutDir = Join-Path $DistRoot "PilotManager"
$ZipPath = Join-Path $DistRoot "PilotManager-win64.zip"

if (-not (Test-Path (Join-Path $VendorRoot "tools\pilot.py"))) {
    throw "Pilot repository root not found: $VendorRoot"
}

if (-not $SkipBuild) {
    Write-Host "[1/5] Building pilot-gui.exe (release)..." -ForegroundColor Cyan
    Stop-Process -Name pilot-gui -Force -ErrorAction SilentlyContinue
    Start-Sleep -Milliseconds 300
    $env:PATH = "$env:USERPROFILE\.cargo\bin;$env:PATH"
    $vcvars = @(
        "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat",
        "C:\Program Files\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat",
        "F:\Code\Env\VisualStudio2022\VC\Auxiliary\Build\vcvars64.bat"
    ) | Where-Object { Test-Path $_ } | Select-Object -First 1
    if ($vcvars) {
        cmd /c "call `"$vcvars`" && cd /d `"$GuiDir`" && npm run tauri build"
    } else {
        Push-Location $GuiDir
        npm run tauri build
        Pop-Location
    }
    if ($LASTEXITCODE -ne 0) { throw "tauri build failed" }
}

$ExePath = Join-Path $GuiDir "src-tauri\target\release\pilot-gui.exe"
if (-not (Test-Path $ExePath)) {
    throw "Missing release binary: $ExePath"
}

Write-Host "[2/5] Preparing official Python $PythonVersion Embeddable..." -ForegroundColor Cyan
New-Item -ItemType Directory -Force -Path $CacheDir | Out-Null
$PyZipName = "python-$PythonVersion-embed-amd64.zip"
$PyZipPath = Join-Path $CacheDir $PyZipName
$PyUrl = "https://www.python.org/ftp/python/$PythonVersion/$PyZipName"

if (-not (Test-Path $PyZipPath)) {
    Write-Host "  Downloading $PyUrl ..."
    curl.exe -fL --retry 3 -o $PyZipPath $PyUrl
    if ($LASTEXITCODE -ne 0) { throw "Failed to download $PyUrl" }
}

if (Test-Path $OutDir) { Remove-Item -Recurse -Force $OutDir }
$PyOutDir = Join-Path $OutDir "runtime\python"
$SitePkgDir = Join-Path $PyOutDir "Lib\site-packages"
$PilotOutDir = Join-Path $OutDir "runtime\pilot"

New-Item -ItemType Directory -Force -Path $PyOutDir, $SitePkgDir, $PilotOutDir | Out-Null
Copy-Item $ExePath (Join-Path $OutDir "pilot-gui.exe")
Expand-Archive -Path $PyZipPath -DestinationPath $PyOutDir -Force

# Enable site-packages and Pilot script roots in python3xx._pth
$pthFile = Get-ChildItem -Path $PyOutDir -Filter "python*._pth" | Select-Object -First 1
if (-not $pthFile) { throw "python*._pth not found in $PyOutDir" }
$zipEntry = (Get-Content $pthFile.FullName | Select-Object -First 1)
$pthLines = @(
    $zipEntry,
    ".",
    "Lib\site-packages",
    "..\pilot\tools",
    "..\pilot\patch",
    "import site"
)
Set-Content -Path $pthFile.FullName -Value $pthLines -Encoding ASCII

Write-Host "[3/5] Installing camera dependencies into portable site-packages..." -ForegroundColor Cyan
$pyMajorMinor = ($PythonVersion.Split(".")[0..1]) -join "."
python -m pip install --only-binary=:all: --python-version $pyMajorMinor --platform win_amd64 --no-compile --target $SitePkgDir -r (Join-Path $VendorRoot "requirements-camera.txt")
if ($LASTEXITCODE -ne 0) { throw "pip install failed" }

Write-Host "[4/5] Copying minimal Pilot runtime files..." -ForegroundColor Cyan
function Copy-CleanTree($src, $dst) {
    New-Item -ItemType Directory -Force -Path $dst | Out-Null
    Get-ChildItem -Path $src -Force | ForEach-Object {
        if ($_.Name -in @("__pycache__", "tests", ".pytest_cache")) { return }
        $target = Join-Path $dst $_.Name
        if ($_.PSIsContainer) {
            Copy-CleanTree $_.FullName $target
        } else {
            Copy-Item $_.FullName $target -Force
        }
    }
}

# tools/
New-Item -ItemType Directory -Force -Path (Join-Path $PilotOutDir "tools") | Out-Null
Copy-Item (Join-Path $VendorRoot "tools\pilot.py") (Join-Path $PilotOutDir "tools\pilot.py")
Copy-CleanTree (Join-Path $VendorRoot "tools\pilot_tool") (Join-Path $PilotOutDir "tools\pilot_tool")
Copy-CleanTree (Join-Path $VendorRoot "tools\vendor\pmca-re") (Join-Path $PilotOutDir "tools\vendor\pmca-re")

# patch/ (runtime scripts + prebuilt flasher .so only)
$patchDst = Join-Path $PilotOutDir "patch"
New-Item -ItemType Directory -Force -Path $patchDst | Out-Null
foreach ($f in @("on_camera.py", "on_camera_config.py", "cp_flash.py", "prepare_ap.py", "cpload_run.py", "pilot_ap_flash.so", "pilot_cp_flash.so")) {
    Copy-Item (Join-Path $VendorRoot "patch\$f") (Join-Path $patchDst $f)
}

# targets/, build/pilot.so, metadata JSONs
New-Item -ItemType Directory -Force -Path (Join-Path $PilotOutDir "targets\a6700"), (Join-Path $PilotOutDir "build"), (Join-Path $PilotOutDir "modules") | Out-Null
Copy-Item (Join-Path $VendorRoot "targets\a6700\patch.json") (Join-Path $PilotOutDir "targets\a6700\patch.json")
Copy-Item (Join-Path $VendorRoot "build\pilot.so") (Join-Path $PilotOutDir "build\pilot.so")
Copy-Item (Join-Path $VendorRoot "community.json") (Join-Path $PilotOutDir "community.json")
Copy-Item (Join-Path $VendorRoot "models.json") (Join-Path $PilotOutDir "models.json")
Copy-Item (Join-Path $VendorRoot "modules\modules.json") (Join-Path $PilotOutDir "modules\modules.json")

# Bundled lightweight libwdi WinUSB installer (optional if built in .cache/wdi-build)
$wdiExe = Join-Path $CacheDir "wdi-build\wdi-simple.exe"
if (Test-Path $wdiExe) {
    $drvOut = Join-Path $OutDir "runtime\driver"
    New-Item -ItemType Directory -Force -Path $drvOut | Out-Null
    Copy-Item $wdiExe (Join-Path $drvOut "wdi-simple.exe") -Force
}

Write-Host "[5/5] Creating portable zip archive..." -ForegroundColor Cyan
if (Test-Path $ZipPath) { Remove-Item -Force $ZipPath }
Compress-Archive -Path $OutDir -DestinationPath $ZipPath -CompressionLevel Optimal

$zipSizeMB = [math]::Round((Get-Item $ZipPath).Length / 1MB, 2)
Write-Host ""
Write-Host "DONE! Portable package ready:" -ForegroundColor Green
Write-Host "  Folder : $OutDir"
Write-Host "  Zip    : $ZipPath ($zipSizeMB MB)"

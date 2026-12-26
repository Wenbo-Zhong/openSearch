# SPDX-License-Identifier: GPL-3.0-or-later
# Run with the same MinGW-w64 and Ninja as the desktop application.
param([ValidateRange(1, 128)][int]$Jobs = 14)
$ErrorActionPreference = 'Stop'
$work = Join-Path (Split-Path -Parent $PSScriptRoot) 'build-wx-deps'
New-Item -ItemType Directory -Path $work -Force | Out-Null
Push-Location -LiteralPath $work
try {
    $archive = 'wxWidgets-3.4.0.7z'
    $sha = '374190ddb662baaa8dfd186bff75b9d484641f307f9b8da72872cf50f5a4a433'
    $url = "https://github.com/wxWidgets/wxWidgets/releases/download/v3.4.0/$archive"
    if (!(Test-Path -LiteralPath $archive -PathType Leaf) -or
        (Get-FileHash -LiteralPath $archive -Algorithm SHA256).Hash -ne $sha) {
        $partial = "$archive.$PID.part"
        try {
            curl.exe --fail --location --retry 3 --connect-timeout 30 --output $partial $url
            if ($LASTEXITCODE) { throw "Download failed: $url" }
            if ((Get-FileHash -LiteralPath $partial -Algorithm SHA256).Hash -ne $sha) {
                throw "SHA-256 mismatch: $archive"
            }
            Move-Item -LiteralPath $partial -Destination $archive -Force
        } finally {
            if (Test-Path -LiteralPath $partial) { Remove-Item -LiteralPath $partial }
        }
    }
    if (!(Test-Path -LiteralPath 'source/CMakeLists.txt' -PathType Leaf) -or
        !(Test-Path -LiteralPath 'source/.archive-sha256' -PathType Leaf) -or
        ([string](Get-Content -LiteralPath 'source/.archive-sha256' -Raw)).Trim() -ne $sha) {
        New-Item -ItemType Directory -Path source -Force | Out-Null
        tar.exe -xf $archive -C source
        if ($LASTEXITCODE) { throw "Extraction failed: $archive" }
        Set-Content -LiteralPath 'source/.archive-sha256' -Value $sha -Encoding ASCII
    }

    $prefix = Join-Path $work 'install'
    $options = @(
        '-DCMAKE_BUILD_TYPE=Release', "-DCMAKE_INSTALL_PREFIX=$prefix",
        '-DwxBUILD_INSTALL=ON', '-DwxBUILD_SHARED=OFF', '-DwxBUILD_CXX_STANDARD=20',
        '-DwxBUILD_SAMPLES=OFF', '-DwxBUILD_TESTS=OFF', '-DwxBUILD_DEMOS=OFF',
        '-DwxBUILD_LOCALES=OFF', '-DwxUSE_LIBPNG=builtin', '-DwxUSE_ZLIB=builtin',
        '-DwxUSE_NANOSVG=builtin'
    )
    foreach ($feature in 'WEBVIEW','WEBREQUEST','XRC','XML','EXPAT','STC','MEDIACTRL',
            'HTML','WXHTML_HELP','AUI','PROPGRID','RIBBON','RICHTEXT','LIBJPEG',
            'LIBTIFF','LIBWEBP','REGEX') {
        $options += "-DwxUSE_${feature}=OFF"
    }
    cmake -S source -B build -G Ninja @options
    if ($LASTEXITCODE) { throw 'wxWidgets configuration failed' }
    cmake --build build --parallel $Jobs --target install
    if ($LASTEXITCODE) { throw 'wxWidgets build or installation failed' }
    Write-Output "wxWidgets ready. Configure openSearch with -DCMAKE_PREFIX_PATH=$prefix"
} finally {
    Pop-Location
}

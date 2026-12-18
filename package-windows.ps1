# Run after setup-windows.sh from a shell with the UCRT64 bin directory in PATH.
param([string]$Build = "$PSScriptRoot/build/windows")
$ErrorActionPreference = 'Stop'
$bin = Split-Path (Get-Command windeployqt.exe).Source
$prefix = Split-Path $bin
$dest = (New-Item -ItemType Directory -Path "$Build/WEMU-Windows").FullName
Copy-Item "$Build/core/wemu.exe", "$Build/core/wemu_shader_lower.exe", "$Build/gui/appgui.exe",
          "$PSScriptRoot/LICENSE", "$PSScriptRoot/THIRD_PARTY_LICENSES.md", "$bin/ffmpeg.exe" $dest
# SDL2-compat loads SDL3 by name, so it is absent from the PE imports.
if (Test-Path "$bin/SDL3.dll") { Copy-Item "$bin/SDL3.dll" $dest }

windeployqt.exe --release --no-translations --no-opengl-sw --qmldir "$PSScriptRoot/gui/qml" "$dest/appgui.exe"
if ($LASTEXITCODE) { throw 'Qt deployment failed' }
@"
[Paths]
Prefix=.
Plugins=.
QmlImports=qml
Libraries=.
Binaries=.
"@ | Set-Content "$dest/qt.conf" -Encoding ascii

# Follow transitive imports from both executables and Qt plugins. Only copy
# dependencies provided by the same toolchain, never Windows system DLLs.
$todo = [Collections.Generic.Queue[string]]::new()
foreach ($file in Get-ChildItem $dest -Recurse -Include *.exe,*.dll) {
    $todo.Enqueue($file.FullName)
}
while ($todo.Count) {
    $file = $todo.Dequeue()
    $imports = objdump.exe -p $file | Select-String 'DLL Name:'
    if ($LASTEXITCODE) { throw "Cannot inspect $file" }
    foreach ($line in $imports) {
        $lib = ($line.Line -split 'DLL Name: ')[1].Trim()
        if ((Test-Path -LiteralPath "$bin/$lib") -and !(Test-Path -LiteralPath "$dest/$lib")) {
            Copy-Item -LiteralPath "$bin/$lib" -Destination $dest
            $todo.Enqueue("$dest/$lib")
        }
    }
}
Copy-Item "$prefix/share/licenses" "$dest/licenses" -Recurse
Copy-Item "$Build/_deps/wemu_soundtouch-src/COPYING*" "$dest/licenses"
Write-Output "Launch $dest/appgui.exe"

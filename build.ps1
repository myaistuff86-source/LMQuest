# Builds LMQuest.apk from this folder. Uses the Android SDK, NDK and Java already on this PC; downloads CMake
# and Ninja (official GitHub releases, fingerprint-checked) into the tools folder next to it. Installs nothing.
# With -Release it makes LMQuest-release.apk, the one to share. -NoBhaptics leaves bHaptics' library out.
param([switch]$Release, [switch]$NoBhaptics)
$ProgressPreference = "SilentlyContinue"
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
$here = $PSScriptRoot; $base = Split-Path $here; $b = "$base\b"; $t = "$base\tools"; $o = "$base\apk"
function Stop-Here($m, $log) {
    Write-Host "STOP: $m" -ForegroundColor Red
    if ($log -and (Test-Path $log)) {
        $e = @(Select-String -Path $log -Pattern 'error[: ]|FAILED:|CMake Error|undefined symbol|No such file' | Select-Object -First 12 | ForEach-Object { $_.Line })
        if ($e.Count) { $e } else { Get-Content $log -Tail 20 }
        Write-Host "(full log: $log)"
    }
    exit 1
}
# --- tools on this PC
$sdk = "$env:LOCALAPPDATA\Android\Sdk"
if (-not (Test-Path $sdk)) { Stop-Here "Android SDK not found at $sdk" }
$ndk = Get-ChildItem "$sdk\ndk" -Directory -ErrorAction SilentlyContinue | Where-Object { $_.Name -match '^\d+(\.\d+)+$' -and [int]$_.Name.Split('.')[0] -ge 27 } | Sort-Object { [version]$_.Name } | Select-Object -First 1
if (-not $ndk) { Stop-Here "no NDK 27 or newer in $sdk\ndk" }
$bt = Get-ChildItem "$sdk\build-tools" -Directory -ErrorAction SilentlyContinue | Where-Object { $_.Name -match '^\d+\.\d+\.\d+$' } | Sort-Object { [version]$_.Name } | Select-Object -Last 1
if (-not $bt) { Stop-Here "no build-tools in $sdk\build-tools" }
$pf = Get-ChildItem "$sdk\platforms" -Directory -ErrorAction SilentlyContinue | Where-Object { $_.Name -match '^android-(\d+)' } | Sort-Object { [int]($_.Name -replace '^android-(\d+).*', '$1') } | Select-Object -Last 1
if (-not $pf -or [int]($pf.Name -replace '^android-(\d+).*', '$1') -lt 35) { Stop-Here "Android platform 35 or newer is needed; found: $($pf.Name)" }
$jar = "$($pf.FullName)\android.jar"
$jdk = @(Get-ChildItem "$HOME\.jdks" -Directory -ErrorAction SilentlyContinue | ForEach-Object { $_.FullName }) + "$env:ProgramFiles\Android\Android Studio\jbr", "$env:JAVA_HOME" | Where-Object { $_ -and (Test-Path "$_\bin\javac.exe") } | Select-Object -First 1
if (-not $jdk) { Stop-Here "no Java JDK found" }
Write-Host "NDK $($ndk.Name), build-tools $($bt.Name), $($pf.Name), Java $jdk"
New-Item -ItemType Directory -Force $t, $o | Out-Null
function Get-Tool($url, $sha, $dir) {
    if (Test-Path "$t\$dir") { return }
    $z = "$t\$dir.zip"; Write-Host "Downloading $dir..."
    Invoke-WebRequest $url -OutFile $z -UseBasicParsing
    if ((Get-FileHash $z).Hash -ne $sha) { Remove-Item $z; Stop-Here "$dir did not download correctly" }
    Expand-Archive $z "$t\$dir" -Force; Remove-Item $z
}
Get-Tool "https://github.com/Kitware/CMake/releases/download/v3.31.6/cmake-3.31.6-windows-x86_64.zip" "d163cd3ab4959b0a53fa8988f2ddbd2e6c501658201e6a154386bad9dbe4f836" "cmake"
Get-Tool "https://github.com/ninja-build/ninja/releases/download/v1.12.1/ninja-win.zip" "f550fec705b6d6ff58f2db3c374c2277a37691678d6aba463adcbb129108467a" "ninja"
# bHaptics' own library, from their GitHub (a fixed version, fingerprint-checked). Without it the app only lacks their gear.
$feel = "$t\bhaptics\classes.jar"
if (-not $NoBhaptics -and -not (Test-Path $feel)) {
    try {
        Write-Host "Downloading the bHaptics library..."
        $z = "$t\bhaptics.zip"
        Invoke-WebRequest "https://raw.githubusercontent.com/bhaptics/tact-android/35b2e4cfd5f6a870ad88d2db1fda4c42967e8e89/libs/bhaptics_manager.aar" -OutFile $z -UseBasicParsing -ErrorAction Stop
        if ((Get-FileHash $z).Hash -ne "d7296e397b521d29538275b7e7502d532de57bab072f5af4f72b756d6c53ce17") { throw "wrong fingerprint" }
        Expand-Archive $z "$t\bhaptics" -Force -ErrorAction Stop
    } catch { Write-Host "The bHaptics library could not be downloaded ($_). The app is built without it." -ForegroundColor Yellow }
    Remove-Item "$t\bhaptics.zip" -ErrorAction SilentlyContinue
}
if ($Release -and -not $NoBhaptics -and -not (Test-Path $feel)) { Stop-Here "the bHaptics library is missing, and the version to share needs it (or build with -NoBhaptics)" }
# The compiler that makes the game code on the headset: Zig's program for its kind of chip, from Python's package index (a fixed
# version, fingerprint-checked). Without it the app only lacks "Make the game code here".
Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem
$comp = "$t\compiler\libcompiler.so"
if (-not (Test-Path $comp)) {
    try {
        Write-Host "Downloading the headset's compiler (94 MB)..."
        $z = "$t\compiler.zip"
        Invoke-WebRequest "https://files.pythonhosted.org/packages/91/72/bb7c4f098ba3e535fa2ebefd9f26327ba63fb0672562959255cb5dd37aff/ziglang-0.17.1-py3-none-manylinux_2_17_aarch64.manylinux2014_aarch64.musllinux_1_1_aarch64.whl" -OutFile $z -UseBasicParsing -ErrorAction Stop
        if ((Get-FileHash $z).Hash -ne "b7c5f02fccd40f89b999ee16a1f5ddced56e6182370f8affe494bcf8a28cf07e") { throw "wrong fingerprint" }
        New-Item -ItemType Directory -Force "$t\compiler" | Out-Null
        $whl = [IO.Compression.ZipFile]::OpenRead($z)
        try { [IO.Compression.ZipFileExtensions]::ExtractToFile($whl.GetEntry("ziglang/zig"), "$comp.part", $true) } finally { $whl.Dispose() }
        Move-Item "$comp.part" $comp -Force
    } catch { Write-Host "The headset's compiler could not be downloaded ($_). The app is built without it." -ForegroundColor Yellow }
    Remove-Item "$t\compiler.zip" -ErrorAction SilentlyContinue
}
$cmake = "$t\cmake\cmake-3.31.6-windows-x86_64\bin\cmake.exe"; $ninja = "$t\ninja\ninja.exe" -replace '\\', '/'
# --- the engine
Write-Host "1/3 Preparing (downloads the graphics libraries the first time)..."
$tc = "$($ndk.FullName)\build\cmake\android.toolchain.cmake" -replace '\\', '/'
& $cmake -S $here -B $b -G Ninja "-DCMAKE_MAKE_PROGRAM=$ninja" "-DCMAKE_TOOLCHAIN_FILE=$tc" -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-33 -DANDROID_STL=c++_static -DCMAKE_BUILD_TYPE=Release *> "$base\prepare.log"
if ($LASTEXITCODE -ne 0) { Stop-Here "preparing failed" "$base\prepare.log" }
Write-Host "2/3 Building the engine (this is the long part)..."
& $cmake --build $b --target main *> "$base\build.log"
if ($LASTEXITCODE -ne 0) { Stop-Here "building failed" "$base\build.log" }
$so = "$b\libmain.so"
if (-not (Test-Path $so)) { Stop-Here "libmain.so is missing" "$base\build.log" }
# --- the app
Write-Host "3/3 Packing the app..."
Remove-Item "$o\*" -Recurse -Force -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force "$o\classes", "$o\dex", "$o\assets" | Out-Null
& "$($ndk.FullName)\toolchains\llvm\prebuilt\windows-x86_64\bin\llvm-strip.exe" --strip-debug -o "$o\libmain.so" $so
Copy-Item "$here\app\pipelines.bin" "$o\assets"
Copy-Item "$here\licenses" "$o\assets\licenses" -Recurse
$manifest = "$here\app\AndroidManifest.xml"
if ($Release) {
    $manifest = "$o\AndroidManifest.xml"
    [IO.File]::WriteAllText($manifest, [IO.File]::ReadAllText("$here\app\AndroidManifest.xml").Replace('android:debuggable="true" ', ''))
}
$apk = if ($Release) { "$base\LMQuest-release.apk" } else { "$base\LMQuest.apk" }
$src = Get-ChildItem "$here\app\java", "$here\aurora\platforms\android\java", "$b\_deps\sdl-src\android-project\app\src\main\java" -Recurse -Filter *.java | ForEach-Object { '"' + ($_.FullName -replace '\\', '/') + '"' }
[IO.File]::WriteAllLines("$o\java.txt", [string[]]$src)
$log = "$base\pack.log"
& "$jdk\bin\javac.exe" -nowarn -encoding UTF-8 -source 11 -target 11 -cp $jar -d "$o\classes" "@$o\java.txt" *> $log
if ($LASTEXITCODE -ne 0) { Stop-Here "the Java part failed" $log }
$cls = @(Get-ChildItem "$o\classes" -Recurse -Filter *.class | ForEach-Object { $_.FullName })
$dexed = $false
foreach ($more in @(@($feel), @())) {  # with the bHaptics library; if that fails, without
    if ($more.Count -and ($NoBhaptics -or -not (Test-Path $feel))) { continue }
    if (-not $more.Count -and $Release -and -not $NoBhaptics) { break }
    [IO.File]::WriteAllLines("$o\classes.txt", [string[]]($cls + $more))
    & "$jdk\bin\java.exe" -cp "$($bt.FullName)\lib\d8.jar" com.android.tools.r8.D8 --release --min-api 33 --lib $jar --output "$o\dex" "@$o\classes.txt" *> $log
    if ($LASTEXITCODE -eq 0) { $dexed = $true; break }
}
if (-not $dexed) { Stop-Here "the Java part (dex) failed" $log }
& "$($bt.FullName)\aapt2.exe" link -o "$o\raw.apk" --manifest $manifest -I $jar -A "$o\assets" *> $log
if ($LASTEXITCODE -ne 0) { Stop-Here "packing failed" $log }
$zip = [IO.Compression.ZipFile]::Open("$o\raw.apk", "Update")
[void][IO.Compression.ZipFileExtensions]::CreateEntryFromFile($zip, "$o\dex\classes.dex", "classes.dex")
[void][IO.Compression.ZipFileExtensions]::CreateEntryFromFile($zip, "$o\libmain.so", "lib/arm64-v8a/libmain.so")
[void][IO.Compression.ZipFileExtensions]::CreateEntryFromFile($zip, "$here\openxr\lib\libopenxr_loader.so", "lib/arm64-v8a/libopenxr_loader.so")
if (Test-Path $comp) { [void][IO.Compression.ZipFileExtensions]::CreateEntryFromFile($zip, $comp, "lib/arm64-v8a/libcompiler.so") }
$zip.Dispose()
& "$($bt.FullName)\zipalign.exe" -f 4 "$o\raw.apk" "$o\aligned.apk" *> $log
if ($LASTEXITCODE -ne 0) { Stop-Here "zipalign failed" $log }
$ks = "$HOME\.android\debug.keystore"
if (-not (Test-Path $ks)) {
    New-Item -ItemType Directory -Force "$HOME\.android" | Out-Null
    & "$jdk\bin\keytool.exe" -genkeypair -keystore $ks -storepass android -keypass android -alias androiddebugkey -keyalg RSA -keysize 2048 -validity 10000 -dname "CN=Android Debug,O=Android,C=US" *> $log
}
& "$jdk\bin\java.exe" -jar "$($bt.FullName)\lib\apksigner.jar" sign --ks $ks --ks-pass pass:android --key-pass pass:android --ks-key-alias androiddebugkey --out $apk "$o\aligned.apk" *> $log
if ($LASTEXITCODE -ne 0) { Stop-Here "signing failed" $log }
Write-Host ("SUCCESS: $apk ({0:N1} MB)" -f ((Get-Item $apk).Length / 1MB)) -ForegroundColor Green

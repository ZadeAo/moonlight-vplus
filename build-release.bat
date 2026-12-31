@echo off
setlocal EnableExtensions

rem One-click signed Release build for Moonlight V+ (nonRootRelease).
rem Any variable below can be overridden in the environment before running.

set "ROOT=%~dp0"
set "PARENT=%ROOT%.."

if not defined JAVA_HOME set "JAVA_HOME=D:\Program Files\Android\Android Studio\jbr"
if not defined ANDROID_HOME set "ANDROID_HOME=D:\Android\Sdk"
if not defined ANDROID_SDK_ROOT set "ANDROID_SDK_ROOT=%ANDROID_HOME%"
if not defined AUDIO_HAPTICS_SDK_DIR set "AUDIO_HAPTICS_SDK_DIR=%PARENT%\moonlight-audio-haptics"
if not defined KEYSTORE_PATH if exist "%PARENT%\signing.properties" (
    for /f "usebackq tokens=1,* delims==" %%A in ("%PARENT%\signing.properties") do (
        if /i "%%A"=="storeFile" if not defined KEYSTORE_PATH set "KEYSTORE_PATH=%%B"
        if /i "%%A"=="storePassword" if not defined KEYSTORE_PASSWORD set "KEYSTORE_PASSWORD=%%B"
        if /i "%%A"=="keyAlias" if not defined KEY_ALIAS set "KEY_ALIAS=%%B"
        if /i "%%A"=="keyPassword" if not defined KEY_PASSWORD set "KEY_PASSWORD=%%B"
    )
)
if not defined KEYSTORE_PATH set "KEYSTORE_PATH=%PARENT%\zade-release.jks"
if not defined KEY_ALIAS set "KEY_ALIAS=zade"
if not defined KEY_PASSWORD set "KEY_PASSWORD=%KEYSTORE_PASSWORD%"

if not exist "%JAVA_HOME%\bin\java.exe" (
    echo [ERROR] JDK not found: "%JAVA_HOME%"
    echo Set JAVA_HOME to a JDK 17+ installation and retry.
    exit /b 1
)
if not exist "%ANDROID_HOME%\platforms" (
    echo [ERROR] Android SDK not found: "%ANDROID_HOME%"
    echo Set ANDROID_HOME to the Android SDK directory and retry.
    exit /b 1
)
if not exist "%AUDIO_HAPTICS_SDK_DIR%\platform\android\build.gradle" (
    echo [ERROR] audio-haptics SDK not found: "%AUDIO_HAPTICS_SDK_DIR%"
    echo Set AUDIO_HAPTICS_SDK_DIR to the moonlight-audio-haptics checkout and retry.
    exit /b 1
)
if not exist "%KEYSTORE_PATH%" (
    echo [ERROR] Keystore not found: "%KEYSTORE_PATH%"
    exit /b 1
)
if not defined KEYSTORE_PASSWORD (
    echo [ERROR] KEYSTORE_PASSWORD is not set.
    echo Set signing env vars or create "%PARENT%\signing.properties" and retry.
    exit /b 1
)
if not exist "%ROOT%gradlew.bat" (
    echo [ERROR] gradlew.bat not found in: "%ROOT%"
    exit /b 1
)

cd /d "%ROOT%"
if errorlevel 1 (
    echo [ERROR] Failed to enter project directory.
    exit /b 1
)

echo [INFO] Building :app:assembleNonRootRelease ...
call gradlew.bat :app:assembleNonRootRelease --console=plain %*
if errorlevel 1 (
    echo [ERROR] Gradle build failed.
    exit /b 1
)

set "APK=%ROOT%app\build\outputs\apk\nonRoot\release\app-nonRoot-release.apk"
if not exist "%APK%" (
    echo [ERROR] Expected APK not found: "%APK%"
    exit /b 1
)

set "BUILD_TIME="
for /f "usebackq delims=" %%I in (`powershell -NoProfile -Command "Get-Date -Format 'yyyyMMdd-HHmmss'"`) do set "BUILD_TIME=%%I"
if not defined BUILD_TIME (
    echo [ERROR] Failed to get build timestamp.
    exit /b 1
)

set "GIT_HASH="
for /f "usebackq delims=" %%I in (`git rev-parse --short^=8 HEAD 2^>nul`) do set "GIT_HASH=%%I"
set "GIT_TAG="
for /f "usebackq delims=" %%I in (`git describe --tags --exact-match HEAD 2^>nul`) do set "GIT_TAG=%%I"
if defined GIT_TAG set "GIT_TAG=%GIT_TAG:/=-%"

set "OUT_NAME=moonlight-vplus-release"
if defined GIT_TAG set "OUT_NAME=%OUT_NAME%-%GIT_TAG%"
if defined GIT_HASH set "OUT_NAME=%OUT_NAME%-%GIT_HASH%"
set "OUT_NAME=%OUT_NAME%-%BUILD_TIME%.apk"

set "OUT=%PARENT%\%OUT_NAME%"
copy /y "%APK%" "%OUT%" >nul
if errorlevel 1 (
    echo [ERROR] Failed to copy APK to "%OUT%"
    exit /b 1
)

echo [OK] Signed Release APK: "%OUT%"
exit /b 0

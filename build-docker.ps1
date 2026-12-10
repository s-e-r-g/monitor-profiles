# Build MonitorProfiles.exe and the installer in the dev container image (needs Docker Desktop).
# Output: MonitorProfiles.exe and out\MonitorProfiles-Setup-<version>.exe
$ErrorActionPreference = 'Stop'
Set-Location $PSScriptRoot
docker build -t monitor-profiles-build .devcontainer
if ($LASTEXITCODE) { exit $LASTEXITCODE }
docker run --rm -v "${PWD}:/src" monitor-profiles-build
exit $LASTEXITCODE

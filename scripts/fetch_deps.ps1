param(
    [switch]$Portable,
    [switch]$NodeApi,
    [switch]$All
)

if ($All) {
    $Portable = $true
    $NodeApi = $true
}

$ErrorActionPreference = "Stop"

$RootDir = Split-Path -Parent $PSScriptRoot
$ThirdPartyDir = Join-Path $RootDir "third_party"
New-Item -ItemType Directory -Force -Path $ThirdPartyDir | Out-Null

function Fetch-Repo {
    param(
        [string]$Name,
        [string]$Url,
        [string]$Tag
    )
    $Dest = Join-Path $ThirdPartyDir $Name
    if (Test-Path (Join-Path $Dest ".git")) {
        $existing = git -C $Dest tag --points-at HEAD 2>$null
        if ($existing -contains $Tag) {
            Write-Host "[fetch_deps] $Name ($Tag) already present at $Dest"
            return
        }
        Write-Host "[fetch_deps] Updating $Name to pinned tag $Tag..."
        git -C $Dest fetch --depth 1 origin "refs/tags/${Tag}:refs/tags/${Tag}"
        git -C $Dest checkout --force "tags/$Tag"
        return
    }
    if (Test-Path $Dest) {
        throw "[fetch_deps] ERROR: $Dest exists and is not a git repository."
    }
    Write-Host "[fetch_deps] Cloning $Name @ $Tag from $Url..."
    git clone --depth 1 --branch $Tag -c advice.detachedHead=false $Url $Dest
}

Fetch-Repo "lexbor"     "https://github.com/lexbor/lexbor.git"      "v3.0.1"
Fetch-Repo "quickjs-ng" "https://github.com/quickjs-ng/quickjs.git" "v0.19.0"
Fetch-Repo "yyjson"     "https://github.com/ibireme/yyjson.git"     "0.13.0"

if ($Portable) {
    Fetch-Repo "mbedtls" "https://github.com/Mbed-TLS/mbedtls.git" "v3.6.8"
    Fetch-Repo "miniz"   "https://github.com/richgel999/miniz.git" "3.0.2"
}

if ($NodeApi) {
    Fetch-Repo "node-api-headers" "https://github.com/nodejs/node-api-headers.git" "v1.9.0"
}

Write-Host "[fetch_deps] All dependencies fetched successfully."

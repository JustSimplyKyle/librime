# Clones what pk_grammar compiles from Project Key and McBopomofo, at the revisions in sources.txt, into deps\, and
# writes sources.cmake (which CMakeLists.txt includes) with their paths. Run before building librime.
$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
$paths = @{}
foreach ($line in Get-Content (Join-Path $here 'sources.txt')) {
  if ($line -match '^\s*(#|$)') { continue }
  $name, $repo, $rev = $line -split '\s+'
  $dir = Join-Path $here "deps\$name"
  if (-not (Test-Path (Join-Path $dir '.git'))) {
    New-Item -ItemType Directory -Force $dir | Out-Null
    git -C $dir init -q
    if ($LASTEXITCODE) { throw "git init $dir failed" }
  }
  git -C $dir fetch -q --depth 1 "https://github.com/$repo.git" $rev
  if ($LASTEXITCODE) { throw "git fetch $repo $rev failed" }
  git -C $dir -c advice.detachedHead=false checkout -q --force FETCH_HEAD
  if ($LASTEXITCODE) { throw "git checkout $repo $rev failed" }
  $paths[$name] = ($dir -replace '\\', '/')
  Write-Host "$name`: $repo $rev"
}
@"
set(PROJECT_KEY_SRC "$($paths['project-key'])")
set(MCBOPOMOFO_SRC "$($paths['mcbopomofo'])")
"@ | Set-Content -Encoding ascii (Join-Path $here 'sources.cmake')

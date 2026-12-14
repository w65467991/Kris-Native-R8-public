# Local Renode only. This launcher does not scan for or flash physical glasses.
param(
    [ValidateSet('screen','offline','record','voice','task')][string]$Mode='screen',
    [string]$MicPcm,
    [string]$Image,
    [string]$Output
)
$ErrorActionPreference='Stop'
$firmware=(Get-Item $PSScriptRoot).Parent.FullName
$workspace=(Get-Item $firmware).Parent.FullName
$emu=Join-Path $workspace 'RayNeo-emulator'
$local=Join-Path $emu '.local'
if (!$Image) { $Image=Join-Path $firmware 'build/kris-native-r7/sim-image' }
if (!$Output) { $Output=Join-Path $local ('runs/kris-'+$Mode+'-'+(Get-Date -Format 'yyyyMMdd-HHmmss-fff')) }
function LinuxPath([string]$Path) {
    $p=[IO.Path]::GetFullPath($Path)
    if ($p -notmatch '^[A-Za-z]:\\') {throw 'Use a local Windows drive path'}
    return '/mnt/'+$p.Substring(0,1).ToLower()+'/'+$p.Substring(3).Replace('\','/')
}
if (!(Test-Path -LiteralPath (Join-Path $Image 'nuttx_ap.bin'))) {throw 'Missing AP image'}
$wslEnv=$env:WSLENV
$vars=@('DASHSCOPE_API_KEY','KRIS_REGION','KRIS_WORKSPACE')
$savedRenode=$env:RENODE
$saved=@{}
foreach($name in $vars){$saved[$name]=[Environment]::GetEnvironmentVariable($name,'Process')}
try {
    if ($Mode -in 'screen','offline') {
        $phoneArgs=@()
        if ($Mode -eq 'screen') { $phoneArgs+= '--virtual-phone' }
        python -B (Join-Path $emu 'scripts/windows-monitor.py') --ap-image $Image @phoneArgs
    } else {
        if (!$MicPcm -or !(Test-Path -LiteralPath $MicPcm)) {throw 'Supply a synthetic 16 kHz mono PCM16LE file with -MicPcm'}
        $extra=@()
        if ($Mode -ne 'record') {
            if (!$env:DASHSCOPE_API_KEY -or !$env:KRIS_WORKSPACE) {
                $profile=Get-Content -Raw -LiteralPath (Join-Path $local 'kris-user/bailian.dpapi.json') | ConvertFrom-Json
                $plain=[Security.Cryptography.ProtectedData]::Unprotect([Convert]::FromBase64String($profile.dpapi),$null,[Security.Cryptography.DataProtectionScope]::CurrentUser)
                try { $env:DASHSCOPE_API_KEY=[Text.Encoding]::UTF8.GetString($plain) } finally { [Array]::Clear($plain,0,$plain.Length) }
                $env:KRIS_WORKSPACE=$profile.workspace; $env:KRIS_REGION=$profile.region
            }
            $env:WSLENV=(@($wslEnv)+$vars | Where-Object {$_}) -join ':'
            $extra=@('--'+$Mode)
        }
        $py=(LinuxPath $local)+'/companion-wsl/bin/python'
        $renode=(LinuxPath $local)+'/tools/renode-1.17.1-linux/renode_1.17.1-portable/renode'
        $service=@('TMPDIR=/dev/shm',"RENODE=$renode",'KRIS_SAVE_REPLY=1',('RAYNEO_MIC_PCM='+(LinuxPath $MicPcm)))
        if ($Mode -eq 'task') { $service+=('KRIS_OPENCODE='+(LinuxPath (Get-Command opencode.exe).Source)) }
        wsl -d Ubuntu --exec env @service $py -B ((LinuxPath $emu)+'/Tests/verify_native_audio.py') (LinuxPath $Image) --out (LinuxPath $Output) @extra
    }
    if ($LASTEXITCODE) {throw "Kris run failed with code $LASTEXITCODE"}
} finally {
    $env:WSLENV=$wslEnv
    $env:RENODE=$savedRenode
    foreach($name in $vars){[Environment]::SetEnvironmentVariable($name,$saved[$name],'Process')}
}

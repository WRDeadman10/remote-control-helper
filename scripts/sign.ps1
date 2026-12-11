<#
.SYNOPSIS
  Authenticode-signs and timestamps Windows binaries (exe, dll, installer) for LOCAL builds.

.DESCRIPTION
  Official releases are signed by SignPath Foundation from GitHub Actions (see .github/workflows/release.yml);
  this script is for local and internal builds. Certificate sources, first match wins:
    1. -Thumbprint      certificate already in Cert:\CurrentUser\My or Cert:\LocalMachine\My
    2. -PfxPath         .pfx file; its password is read from the environment variable named by -PfxPasswordEnv
    3. -SelfSigned      creates/reuses a self-signed "LAN Camera Dev" certificate (trusted only on machines
                        where you import its public certificate; it does NOT stop antivirus warnings elsewhere)

.EXAMPLE
  powershell -File scripts\sign.ps1 -Path build\Release\remote-control-helper.exe -SelfSigned
  $env:SIGN_PFX_PASSWORD = '...'; powershell -File scripts\sign.ps1 -Path dist\*.exe -PfxPath C:\keys\code.pfx
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true, Position = 0)]
    [string[]]$Path,
    [string]$Thumbprint,
    [string]$PfxPath,
    [string]$PfxPasswordEnv = 'SIGN_PFX_PASSWORD',
    [switch]$SelfSigned,
    [string]$TimestampUrl = 'http://timestamp.digicert.com',
    [string]$Description = 'LAN Camera Streaming',
    [switch]$ExportPublicCertificate
)

$ErrorActionPreference = 'Stop'
$selfSignedSubject = 'CN=LAN Camera Dev (self-signed)'

function Find-SignTool {
    $onPath = Get-Command signtool.exe -ErrorAction SilentlyContinue
    if ($onPath) { return $onPath.Source }
    $kits = Join-Path ${env:ProgramFiles(x86)} 'Windows Kits\10\bin'
    if (Test-Path $kits) {
        $found = Get-ChildItem $kits -Recurse -Filter signtool.exe -ErrorAction SilentlyContinue |
            Where-Object { $_.FullName -match '\\x64\\' } |
            Sort-Object FullName -Descending | Select-Object -First 1
        if ($found) { return $found.FullName }
    }
    return $null
}

function Resolve-Certificate {
    if ($Thumbprint) {
        $cert = Get-ChildItem Cert:\CurrentUser\My, Cert:\LocalMachine\My -ErrorAction SilentlyContinue |
            Where-Object { $_.Thumbprint -eq ($Thumbprint -replace '\s', '') } | Select-Object -First 1
        if (-not $cert) { throw "Certificate with thumbprint $Thumbprint was not found." }
        return $cert
    }
    if ($PfxPath) {
        $password = [Environment]::GetEnvironmentVariable($PfxPasswordEnv)
        if (-not $password) { throw "Set the environment variable $PfxPasswordEnv to the PFX password (never pass it on the command line)." }
        $secure = ConvertTo-SecureString $password -AsPlainText -Force
        return New-Object System.Security.Cryptography.X509Certificates.X509Certificate2 (
            (Resolve-Path $PfxPath).Path, $secure,
            [System.Security.Cryptography.X509Certificates.X509KeyStorageFlags]::EphemeralKeySet)
    }
    if ($SelfSigned) {
        $existing = Get-ChildItem Cert:\CurrentUser\My | Where-Object {
            $_.Subject -eq $selfSignedSubject -and $_.NotAfter -gt (Get-Date).AddDays(30) -and
            $_.EnhancedKeyUsageList.ObjectId -contains '1.3.6.1.5.5.7.3.3' } | Select-Object -First 1
        if ($existing) { return $existing }
        Write-Host "Creating self-signed code-signing certificate '$selfSignedSubject' (3 years)..."
        return New-SelfSignedCertificate -Type CodeSigningCert -Subject $selfSignedSubject `
            -KeyAlgorithm RSA -KeyLength 3072 -HashAlgorithm SHA256 `
            -CertStoreLocation Cert:\CurrentUser\My -NotAfter (Get-Date).AddYears(3)
    }
    throw 'Specify a certificate source: -Thumbprint, -PfxPath or -SelfSigned.'
}

$files = @()
foreach ($pattern in $Path) {
    $resolved = Get-ChildItem -Path $pattern -File -ErrorAction SilentlyContinue
    if (-not $resolved) { throw "No file matches '$pattern'." }
    $files += $resolved
}

$cert = Resolve-Certificate
Write-Host "Signing with: $($cert.Subject) [$($cert.Thumbprint)]"
$signTool = Find-SignTool

foreach ($file in $files) {
    if ($signTool -and -not $PfxPath) {
        & $signTool sign /fd SHA256 /sha1 $cert.Thumbprint /tr $TimestampUrl /td SHA256 /d $Description $file.FullName
        if ($LASTEXITCODE -ne 0) { throw "signtool failed for $($file.Name) (exit $LASTEXITCODE)." }
    } else {
        $result = Set-AuthenticodeSignature -FilePath $file.FullName -Certificate $cert `
            -HashAlgorithm SHA256 -TimestampServer $TimestampUrl
        if ($result.Status -notin 'Valid', 'UnknownError') { throw "Signing $($file.Name) failed: $($result.StatusMessage)" }
    }

    $check = Get-AuthenticodeSignature -FilePath $file.FullName
    if (-not $check.SignerCertificate) { throw "$($file.Name) has no signature after signing." }
    # A self-signed certificate reports UnknownError/NotTrusted until it is imported on the verifying machine.
    Write-Host ("  {0}: {1} (signer {2})" -f $file.Name, $check.Status, $check.SignerCertificate.Subject)
}

if ($ExportPublicCertificate -or $SelfSigned) {
    $cerPath = Join-Path (Get-Location) 'lancam-dev-signing.cer'
    Export-Certificate -Cert $cert -FilePath $cerPath | Out-Null
    Write-Host "Public certificate (safe to share): $cerPath"
    Write-Host "Trust it on a machine (admin): Import-Certificate -FilePath .\lancam-dev-signing.cer -CertStoreLocation Cert:\LocalMachine\Root; repeat with ...\TrustedPublisher"
}

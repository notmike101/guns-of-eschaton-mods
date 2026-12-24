# ftm-cli — sends a command to the FreeTextMessages mod over the named pipe
# \\.\pipe\DGFreeTextCLI and prints the game-thread result.
# Usage: .\ftm-cli.ps1 <command> [args...]
#   ping | continue | mpms_post <text> | my_messages | key <FKey> <press|release> <controllerId>
param([Parameter(ValueFromRemainingArguments = $true)][string[]]$Cmd)

if (-not $Cmd -or $Cmd.Count -eq 0) {
    Write-Host "usage: ftm-cli.ps1 <ping|continue|mpms_post <text>|my_messages|key ...>"
    exit 2
}

$line = ($Cmd -join ' ')
$pipe = New-Object System.IO.Pipes.NamedPipeClientStream('.', 'DGFreeTextCLI',
    [System.IO.Pipes.PipeDirection]::InOut, [System.IO.Pipes.PipeOptions]::None)
try {
    $pipe.Connect(5000)
    $pipe.ReadMode = [System.IO.Pipes.PipeTransmissionMode]::Message

    $bytes = [System.Text.Encoding]::UTF8.GetBytes($line + "`n")
    $pipe.Write($bytes, 0, $bytes.Length)
    $pipe.Flush()

    $buf = New-Object byte[] 65536
    $n = $pipe.Read($buf, 0, $buf.Length)
    if ($n -le 0) { Write-Host "ERR no response (pipe closed)"; exit 1 }
    Write-Host ([System.Text.Encoding]::UTF8.GetString($buf, 0, $n).TrimEnd("`n"))
}
catch {
    Write-Host "ERR pipe: $($_.Exception.Message)"
    exit 1
}
finally {
    $pipe.Dispose()
}

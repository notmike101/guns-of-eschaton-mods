# dgctl — sends a command to the DGControlConsole named pipe
# \\.\pipe\DGControlCLI and prints the game-thread result.
# Commands and protocol: see DGControlConsole.md.
# Usage: .\dgctl.ps1 [-TimeoutSec N] <command> [args...]
param(
    [int]$TimeoutSec = 70,
    [Parameter(Position = 0, ValueFromRemainingArguments = $true)][string[]]$Cmd
)

if (-not $Cmd -or $Cmd.Count -eq 0) {
    Write-Host "usage: dgctl.ps1 [-TimeoutSec N] <version|ping|state|find <class> [--limit N]|widgets [substr]|inspect <ref>|help [cmd]|do <adapter>>"
    exit 2
}

if ($TimeoutSec -lt 1 -or $TimeoutSec -gt 3600) {
    Write-Host "usage error: -TimeoutSec must be an integer from 1 to 3600 (got $TimeoutSec)"
    exit 2
}

$line = ($Cmd -join ' ')
$pipe = New-Object System.IO.Pipes.NamedPipeClientStream('.', 'DGControlCLI',
    [System.IO.Pipes.PipeDirection]::InOut, [System.IO.Pipes.PipeOptions]::None)
try {
    $pipe.Connect(5000)
    $pipe.ReadMode = [System.IO.Pipes.PipeTransmissionMode]::Message

    $bytes = [System.Text.Encoding]::UTF8.GetBytes($line + "`n")
    $pipe.Write($bytes, 0, $bytes.Length)
    $pipe.Flush()

    # NamedPipeClientStream has no synchronous read timeout: use ReadAsync
    # + Wait(N). Default 70 s = the server's 60 s game-thread wait + margin.
    $buf = New-Object byte[] 65536
    $readTask = $pipe.ReadAsync($buf, 0, $buf.Length)
    if (-not $readTask.Wait($TimeoutSec * 1000)) {
        Write-Host "ERR read timeout after ${TimeoutSec}s (server may still be processing)"
        exit 1
    }
    $n = $readTask.Result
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

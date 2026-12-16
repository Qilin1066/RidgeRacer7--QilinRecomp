# Parse the scripts players start (through their .bat files) on every machine with PowerShell, without game files:
# a syntax error in one is otherwise found by a player.
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
foreach ($relative in @("tools/build-ridgeracer7.ps1", "tools/analyse-game.ps1")) {
    $tokens = $null
    $parseErrors = $null
    $null = [System.Management.Automation.Language.Parser]::ParseFile(
        (Join-Path $root $relative), [ref]$tokens, [ref]$parseErrors)
    if ($parseErrors.Count) {
        throw "${relative}: $($parseErrors | Out-String)"
    }
    # The player's paths are taken literally: a disc's folder is often named with its product code in brackets
    # ("Ridge Racer 7 [BLUS30001]"), which a cmdlet's -Path (or its first argument, without a name) reads as a wildcard.
    $ast = [System.Management.Automation.Language.Parser]::ParseFile((Join-Path $root $relative), [ref]$tokens, [ref]$parseErrors)
    $literal = @("Test-Path", "Get-Content", "Set-Content", "Select-String")
    $playerPaths = @('$Game', '$gameFile', '$last', '$cache', '$file')
    foreach ($command in $ast.FindAll({ param($node) $node -is [System.Management.Automation.Language.CommandAst] }, $true)) {
        if ($literal -notcontains $command.GetCommandName()) { continue }
        $elements = $command.CommandElements
        $named = @($elements | Where-Object { $_ -is [System.Management.Automation.Language.CommandParameterAst] } | ForEach-Object { $_.ParameterName })
        if ($named -contains "LiteralPath") { continue }
        $first = if ($elements.Count -gt 1) { $elements[1].Extent.Text } else { "" }
        $pathArgument = if ($named -contains "Path") { $elements[[array]::IndexOf(@($elements | ForEach-Object { $_.Extent.Text }), "-Path") + 1].Extent.Text } else { $first }
        if ($playerPaths -contains $pathArgument) {
            throw "${relative}, line $($command.Extent.StartLineNumber): $($command.Extent.Text) reads $pathArgument as a wildcard: use -LiteralPath"
        }
    }
    Write-Host "Parsed $relative"
}

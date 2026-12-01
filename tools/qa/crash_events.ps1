param([int]$Minutes = 120)
$ev = Get-WinEvent -FilterHashtable @{LogName='Application'; StartTime=(Get-Date).AddMinutes(-$Minutes)} -ErrorAction SilentlyContinue |
  Where-Object { $_.Message -match 'AlanWake2|aw2_coop' } | Select-Object -First 8
foreach ($e in $ev) {
  Write-Output ("=== {0} id={1} {2}" -f $e.TimeCreated, $e.Id, $e.ProviderName)
  $lines = ($e.Message -split "`n") | ForEach-Object { $_.Trim() } | Where-Object { $_ -ne '' }
  Write-Output (($lines | Select-Object -First 12) -join ' | ')
}

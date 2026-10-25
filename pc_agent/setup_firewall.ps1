# Run once from an elevated (Administrator) PowerShell.
# Allows only devices on your own local subnet to reach the agent (TCP 8765) and the
# ESP32 discovery responder (UDP 8766). "LocalSubnet" follows whichever network you are on.
$name = "Desk Pod Agent"
Get-NetFirewallRule -DisplayName "$name*" -ErrorAction SilentlyContinue | Remove-NetFirewallRule
New-NetFirewallRule -DisplayName $name -Direction Inbound -Protocol TCP -LocalPort 8765 `
    -RemoteAddress LocalSubnet -Action Allow -Profile Any | Out-Null
New-NetFirewallRule -DisplayName "$name Discovery" -Direction Inbound -Protocol UDP -LocalPort 8766 `
    -RemoteAddress LocalSubnet -Action Allow -Profile Any | Out-Null
Write-Host "Firewall rules created: TCP 8765 and UDP 8766 from the local subnet only."

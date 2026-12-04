# DS-WiFi-Assistant Windows probe: reports what this PC's hotspot features allow.
# Run in *Windows PowerShell* (not PowerShell 7) as Administrator:
#   powershell -ExecutionPolicy Bypass -File probe.ps1          # read-only, changes nothing
#   powershell -ExecutionPolicy Bypass -File probe.ps1 -Try     # also tries open/WEP settings, then restores yours
# Passwords are never printed.
param([switch]$Try)
$ErrorActionPreference = 'Continue'
function Section($t) { Write-Output "`n===== $t" }

Section 'System'
$os = Get-CimInstance Win32_OperatingSystem
Write-Output "$($os.Caption) build $($os.BuildNumber), PowerShell $($PSVersionTable.PSVersion)"
$admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
Write-Output "Administrator: $admin"

Section 'Wi-Fi driver'
netsh wlan show drivers | Select-String -Pattern 'Interface name|Driver  |Vendor|Version|Radio types|Hosted network|Wireless Display|Wi-Fi Direct|Authentication and cipher' -Context 0,0 |
  ForEach-Object { $_.Line.Trim() }
netsh wlan show drivers | Out-String | Select-String -Pattern '(?s)Authentication and cipher supported in infrastructure mode:(.*?)(\r?\n\s*\r?\n|IHV)' |
  ForEach-Object { $_.Matches[0].Groups[1].Value }

# --- WinRT helpers (Windows PowerShell 5.1) ---
Add-Type -AssemblyName System.Runtime.WindowsRuntime
$asTaskAction = [System.WindowsRuntimeSystemExtensions].GetMethods() | Where-Object {
  $_.Name -eq 'AsTask' -and $_.GetParameters().Count -eq 1 -and $_.GetParameters()[0].ParameterType.Name -eq 'IAsyncAction' } | Select-Object -First 1
function AwaitAction($action) { $t = $asTaskAction.Invoke($null, @($action)); $t.Wait(-1) | Out-Null }
function Msg($err) { $e = $err.Exception; while ($e.InnerException) { $e = $e.InnerException }; $e.Message }
$null = [Windows.Networking.Connectivity.NetworkInformation, Windows.Networking.Connectivity, ContentType = WindowsRuntime]
$null = [Windows.Networking.NetworkOperators.NetworkOperatorTetheringManager, Windows.Networking.NetworkOperators, ContentType = WindowsRuntime]
$AuthKind = 'Windows.Networking.NetworkOperators.TetheringWiFiAuthenticationKind' -as [type]

Section 'Mobile Hotspot'
$mgr = $null; $cfg = $null
try {
  $profile = [Windows.Networking.Connectivity.NetworkInformation]::GetInternetConnectionProfile()
  Write-Output "Internet connection: $($profile.ProfileName) (wlan=$($profile.IsWlanConnectionProfile))"
  Write-Output "Capability: $([Windows.Networking.NetworkOperators.NetworkOperatorTetheringManager]::GetTetheringCapabilityFromConnectionProfile($profile))"
  $mgr = [Windows.Networking.NetworkOperators.NetworkOperatorTetheringManager]::CreateFromConnectionProfile($profile)
  Write-Output "State: $($mgr.TetheringOperationalState), clients $($mgr.ClientCount)/$($mgr.MaxClientCount)"
  $cfg = $mgr.GetCurrentAccessPointConfiguration()
  Write-Output "Current: band=$($cfg.Band) passphraseLength=$($cfg.Passphrase.Length)"
  if ($AuthKind) {
    Write-Output "AuthenticationKind now: $($cfg.AuthenticationKind)  (known names: $([enum]::GetNames($AuthKind) -join ', '))"
    foreach ($k in 0..15) {
      try { $ok = $cfg.IsAuthenticationKindSupported([Enum]::ToObject($AuthKind, $k)) } catch { $ok = "error: $(Msg $_)" }
      Write-Output ("  kind {0,2} ({1}): supported={2}" -f $k, [Enum]::ToObject($AuthKind, $k), $ok)
    }
  } else { Write-Output 'TetheringWiFiAuthenticationKind not available on this Windows version (WPA2 only).' }
  foreach ($b in 0..3) {
    try { Write-Output ("  band {0}: supported={1}" -f [Enum]::ToObject([Windows.Networking.NetworkOperators.TetheringWiFiBand], $b), $cfg.IsBandSupported($b)) } catch {}
  }
} catch { Write-Output "Mobile Hotspot API error: $($_.Exception.Message)" }

Section 'Hosted network (older hotspot API)'
Add-Type -TypeDefinition @'
using System; using System.Runtime.InteropServices;
public static class Wlan {
  [DllImport("wlanapi.dll")] public static extern int WlanOpenHandle(uint v, IntPtr r, out uint nv, out IntPtr h);
  [DllImport("wlanapi.dll")] public static extern int WlanCloseHandle(IntPtr h, IntPtr r);
  [DllImport("wlanapi.dll")] public static extern int WlanHostedNetworkQueryProperty(IntPtr h, int op, out uint size, out IntPtr data, out int valueType, IntPtr r);
  [DllImport("wlanapi.dll")] public static extern int WlanHostedNetworkSetProperty(IntPtr h, int op, uint size, IntPtr data, out int reason, IntPtr r);
  [DllImport("wlanapi.dll")] public static extern int WlanHostedNetworkQueryStatus(IntPtr h, out IntPtr status, IntPtr r);
  [DllImport("wlanapi.dll")] public static extern void WlanFreeMemory(IntPtr p);
}
'@
$h = [IntPtr]::Zero; $nv = 0
$rc = [Wlan]::WlanOpenHandle(2, [IntPtr]::Zero, [ref]$nv, [ref]$h)
Write-Output "WlanOpenHandle: $rc"
if ($rc -eq 0) {
  $st = [IntPtr]::Zero
  $rc = [Wlan]::WlanHostedNetworkQueryStatus($h, [ref]$st, [IntPtr]::Zero)
  if ($rc -eq 0) { Write-Output "Hosted network state: $([Runtime.InteropServices.Marshal]::ReadInt32($st)) (0=unavailable 1=idle 2=active)"; [Wlan]::WlanFreeMemory($st) }
  else { Write-Output "QueryStatus: $rc" }
  $size = 0; $data = [IntPtr]::Zero; $vt = 0
  $rc = [Wlan]::WlanHostedNetworkQueryProperty($h, 1, [ref]$size, [ref]$data, [ref]$vt, [IntPtr]::Zero)  # 1 = security settings
  if ($rc -eq 0) {
    Write-Output ("Security: auth={0} cipher={1} (4/7=WPA2-PSK, 4/4=CCMP)" -f [Runtime.InteropServices.Marshal]::ReadInt32($data), [Runtime.InteropServices.Marshal]::ReadInt32($data, 4))
    [Wlan]::WlanFreeMemory($data)
  } else { Write-Output "Query security settings: $rc" }

  if ($Try) {
    # DOT11_AUTH_ALGORITHM: 1=open 2=shared key; DOT11_CIPHER_ALGORITHM: 0=none 1=WEP40 5=WEP104 0x101=WEP
    foreach ($pair in @(@(1, 0, 'open'), @(1, 1, 'WEP-40 open'), @(1, 5, 'WEP-104 open'), @(2, 0x101, 'WEP shared'))) {
      $buf = [Runtime.InteropServices.Marshal]::AllocHGlobal(8)
      [Runtime.InteropServices.Marshal]::WriteInt32($buf, $pair[0]); [Runtime.InteropServices.Marshal]::WriteInt32($buf, 4, $pair[1])
      $reason = 0
      $rc = [Wlan]::WlanHostedNetworkSetProperty($h, 1, 8, $buf, [ref]$reason, [IntPtr]::Zero)
      Write-Output "  Set security to $($pair[2]): result=$rc reason=$reason (0 = accepted)"
      [Runtime.InteropServices.Marshal]::FreeHGlobal($buf)
    }
  }
  [void][Wlan]::WlanCloseHandle($h, [IntPtr]::Zero)
}

Section 'Hotspot settings stored in the registry (names and sizes only)'
foreach ($k in 'HKLM:\SYSTEM\CurrentControlSet\Services\icssvc\Settings', 'HKLM:\SYSTEM\CurrentControlSet\Services\WlanSvc\Parameters\HostedNetworkSettings') {
  if (Test-Path $k) {
    $item = Get-Item $k
    foreach ($n in $item.GetValueNames()) {
      $v = $item.GetValue($n); $len = if ($v -is [array]) { $v.Length } else { "$v".Length }
      Write-Output "  $k : $n ($($item.GetValueKind($n)), $len)"
    }
  } else { Write-Output "  $k : not present" }
}

if ($Try -and $mgr -and $cfg -and $AuthKind) {
  Section 'Trying Mobile Hotspot security types'
  $orig = @{ Ssid = $cfg.Ssid; Pass = $cfg.Passphrase; Band = $cfg.Band; Auth = $cfg.AuthenticationKind }
  foreach ($k in 0..10) {
    $c = $mgr.GetCurrentAccessPointConfiguration()
    try {
      $c.AuthenticationKind = [Enum]::ToObject($AuthKind, $k)
      AwaitAction ($mgr.ConfigureAccessPointAsync($c))
      $back = $mgr.GetCurrentAccessPointConfiguration().AuthenticationKind
      Write-Output "  kind $k : accepted, stored as $back"
    } catch { Write-Output "  kind $k : refused ($(Msg $_))" }
  }
  foreach ($p in '', 'abcde', 'abcdefghijklm') {
    $c = $mgr.GetCurrentAccessPointConfiguration()
    try { $c.Passphrase = $p; AwaitAction ($mgr.ConfigureAccessPointAsync($c)); Write-Output "  passphrase length $($p.Length): accepted" }
    catch { Write-Output "  passphrase length $($p.Length): refused ($(Msg $_))" }
  }
  $c = $mgr.GetCurrentAccessPointConfiguration()
  $c.Ssid = $orig.Ssid; $c.Passphrase = $orig.Pass; $c.Band = $orig.Band; $c.AuthenticationKind = $orig.Auth
  try { AwaitAction ($mgr.ConfigureAccessPointAsync($c)); Write-Output 'Your Mobile Hotspot settings were restored.' }
  catch { Write-Output "WARNING: couldn't restore your Mobile Hotspot settings: $(Msg $_)" }
}
Write-Output "`nDone. Copy everything above and paste it back."

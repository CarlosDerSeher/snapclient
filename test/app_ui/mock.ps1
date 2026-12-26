# Stands in for a board: serves html/app.html and answers its requests with sample data.
#   pwsh -NoProfile -File test/app_ui/mock.ps1        then open http://localhost:8099/
#   -Amp         a board with a TAS5805M (Louder, Audio Brick)
#   -AmpBroken   the same, but the amplifier doesn't answer
param($Page = (Join-Path $PSScriptRoot '../../components/ui_http_server/html/app.html'), [switch]$Amp, [switch]$AmpBroken)
$l=[System.Net.HttpListener]::new();$l.Prefixes.Add('http://localhost:8099/');$l.Start()
$pw='';$sid='';$t0=Get-Date;$sha='a'*64
$general='{"hostname":"amped","mdns_enabled":true,"server_host":"","server_port":0,"wifi_tx_power":80,"dsp_available":true,"status_available":false,"eth_available":false,"pair_available":true,"web_ota_enabled":true,"udp_logger":false}'
$dsp='{"active_flow":3,"volume_curve_db_range":40,"flows":[{"id":"dspfStereo","name":"Stereo","description":"","enum_value":0,"parameters":[]},{"id":"dspfEQBassTreble","name":"EQ","description":"","enum_value":3,"parameters":[{"key":"fc_1","name":"Bass Frequency","unit":"Hz","min":20,"max":500,"default":100,"step":5,"current":100},{"key":"gain_1","name":"g","unit":"dB","min":-15,"max":15,"default":0,"step":1,"current":4},{"key":"fc_3","name":"t","unit":"Hz","min":2000,"max":16000,"default":8000,"step":100,"current":8000},{"key":"gain_3","name":"g","unit":"dB","min":-15,"max":15,"default":0,"step":1,"current":-3}]}]}'
$dev='{"board":"Custom","dac":"PCM51XX","board_name":"amped-esp32s3-plus","chip":"ESP32-S3","cpu_mhz":240,"mac":"02:00:00:00:00:01","build_date":"Dec 25 2026"}'
if($Amp -or $AmpBroken){$general=$general.Replace('"dsp_available"','"dac_available":true,"eq_available":true,"dsp_available"')}
$dacv=[ordered]@{state=3;digital_volume=48;analog_gain=12;dac_mode=0;mod_mode=0;sw_freq=0;bd_freq=0;mixer_mode=1;faults=@(@{name='Clock fault';active=$true},@{name='Over temperature warning';active=$true},@{name='PVDD undervoltage';active=$false})}
$eqv=[ordered]@{eq_mode=1;eq_ui_mode=0;eq_profile_left=0;eq_profile_right=0;channel_gain_left=0;channel_gain_right=0}
0..14|%{$eqv["eq_gain_l_$_"]=0;$eqv["eq_gain_r_$_"]=0}
# as on the board, some values have another name when they are written
$wname=@{modulation_mode='mod_mode';eq_profile_l='eq_profile_left';eq_profile_r='eq_profile_right';channel_gain_l='channel_gain_left';channel_gain_r='channel_gain_right'}
$pair='{"id":"x","name":"amped","on_wifi":true,"role":"none","followers":[]}'
while($l.IsListening){
 $c=$l.GetContext();$q=$c.Request;$r=$c.Response;$p=$q.Url.AbsolutePath;$m=$q.HttpMethod
 $body='';$n=0
 if($m -eq 'POST'){$ms=[IO.MemoryStream]::new();$q.InputStream.CopyTo($ms);$n=$ms.Length;if($n -lt 1000){$body=[Text.Encoding]::UTF8.GetString($ms.ToArray())}}
 $code=200;$type='text/plain';$out='ok';$auth=(!$pw) -or ($sid -and $q.Cookies['sid'].Value -eq $sid)
 if($m -eq 'POST' -and !$q.Headers['X-Snapclient']){$code=403;$out='header'}
 elseif($p -eq '/scene'){$out=[IO.File]::ReadAllText((Join-Path $PSScriptRoot 'scene.html'));$type='text/html; charset=utf-8'}
 elseif($p -eq '/'){$out=[IO.File]::ReadAllText($Page);$type='text/html; charset=utf-8'}
 elseif($p -eq '/api/login'){if($body -ceq $pw){$sid='s1';$r.AppendHeader('Set-Cookie','sid=s1; Path=/; HttpOnly; SameSite=Strict')}else{$code=403;$out='wrong'}}
 elseif(!$auth){$code=401;$out='login required'}
 elseif($p -eq '/api/logout'){$sid=''}
 elseif($p -eq '/api/password'){$o,$w=$body -split "`n",2;if($o -cne $pw){$code=403;$out='wrong'}else{$pw=$w;$sid='s1';$r.AppendHeader('Set-Cookie','sid=s1; Path=/; HttpOnly; SameSite=Strict')}}
 elseif($p -eq '/api/ota/upload'){$sha=$script:next;$out='{"success": true}'}
 elseif($AmpBroken -and $p -eq '/api/dac/settings'){$code=500;$out='{"error": "Failed to retrieve DAC settings"}'}
 elseif($p -in '/api/dac/settings','/api/eq/settings'){$t=if($p -like '*dac*'){$dacv}else{$eqv}
  if($m -eq 'POST'){Write-Host $p $body;foreach($e in ($body|ConvertFrom-Json).PSObject.Properties){$k=if($wname[$e.Name]){$wname[$e.Name]}else{$e.Name};if($t.Contains($k) -and $e.Name -notin $wname.Values){$t[$k]=$e.Value}}}
  $type='application/json';$out=$t|ConvertTo-Json -Compress -Depth 4}
 elseif($p -eq '/post' -or $p -eq '/restart'){}
 else{$type='application/json';switch($p+$q.Url.Query){
  '/api/live'{$h=(0..59|%{"[$(-58-($_*7%11)),$(if($_ -in 20,41){2}else{0})]"}) -join ',';$out='{"up":93784,"password":'+$(if($pw){'true'}else{'false'})+',"connected":true,"playing":true,"volume":45,"muted":false,"buffer_ms":870,"buffer_max":1000,"reset":3,"restart_why":0,"restart_days":0,"dropouts":4,"heap":141000,"heap_min":90000,"psram":6500000,"power_save":false,"snmp":false,"server":"192.0.2.5","server_port":1704,"version":"v1.0","ip":"192.0.2.20","ethernet":false,"ssid":"Home","rssi":-61,"channel":6,"history":['+$h+']}'}
  '/capabilities?tab=general'{$out=$general} '/capabilities?tab=dsp'{$out=$dsp} '/capabilities?tab=device'{$out=$dev}
  '/api/pair'{$out=$pair} '/api/pair/devices'{$out='{"server":true,"devices":[{"id":"y","name":"left","ip":"192.0.2.21","pair_support":true}]}'}
  '/api/ota/status'{$out='{"version":"v1.0","board_name":"amped-esp32s3-plus","sha256":"'+$sha+'","rollback":""}'}
  default{$code=404;$out='{}'}}}
 $script:next='b'*64
 $b=[Text.Encoding]::UTF8.GetBytes($out);$r.StatusCode=$code;$r.ContentType=$type;try{$r.OutputStream.Write($b);$r.Close()}catch{}
}

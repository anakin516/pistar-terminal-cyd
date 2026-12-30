<#
  Pi-Star Terminal - Pi-Star MCP 接口探测工具 (Windows / PowerShell)
  ==========================================================================
  用途:
    Pi-Star OS 2026.12.12.1 的管理面板 "Pi-Star MCP" 官方未公开 HTTP API 端点,
    本脚本从真实设备上把接口"找"出来, 并生成可直接粘进固件的接口表。

  工作方式:
    1. 抓取仪表盘首页
    2. 解析 <script src="..."> 引用的 JS bundle 并下载
    3. 在 HTML / JS 中提取形如 /api/... 的路径字面量
    4. 按关键词打分并排序
    5. 逐个探测 (GET), 记录 HTTP 状态码与 Content-Type
    6. 输出: 终端报告 + 可直接粘贴的 include/pistar_api.h 片段

  用法:
    powershell -ExecutionPolicy Bypass -File tools\pi_star_probe.ps1
    powershell -ExecutionPolicy Bypass -File tools\pi_star_probe.ps1 -Host pi-star.local
    powershell -ExecutionPolicy Bypass -File tools\pi_star_probe.ps1 -Host 192.168.1.50 -User pi-star -Password raspberry
#>
param(
  [string]$Host_ = "",
  [string]$User = "",
  [string]$Password = "",
  [string]$OutDir = "",
  [switch]$NoLogin
)

# ---------------------------------------------------------------- 基础设置
$ErrorActionPreference = "Continue"
if ([string]::IsNullOrWhiteSpace($Host_)) { $Host_ = "pi-star.local" }
if ([string]::IsNullOrWhiteSpace($OutDir)) {
  $OutDir = Join-Path (Get-Location) "pistar_probe_out"
}
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

# 允许自签证书 (Pi-Star 使用自签证书)
[System.Net.ServicePointManager]::ServerCertificateValidationCallback = { $true }
try {
  Add-Type @"
using System.Net;
using System.Net.Security;
public class TrustAll {
  public static bool Check(object sender, X509Certificate cert, X509Chain chain, S509PolicyErrors errors) { return true; }
}
"@ -ErrorAction SilentlyContinue
} catch {}

$PS7 = ($PSVersionTable.PSVersion.Major -ge 7)

function Get-Page {
  param([string]$Url, [string]$Method = "GET", [string]$Body = "", [string]$ContentType = "", [string]$Cookie = "")
  $params = @{
    Uri = $Url; Method = $Method; TimeoutSec = 15; UseBasicParsing = $true
    ErrorAction = "Stop"
  }
  if ($PS7) { $params["SkipCertificateCheck"] = $true }
  if ($Body -ne "") { $params["Body"] = $Body; $params["ContentType"] = $(if ($ContentType -ne "") { $ContentType } else { "application/json" }) }
  if ($Cookie -ne "") { $params["Headers"] = @{ "Cookie" = $Cookie } }
  try {
    $r = Invoke-WebRequest @params
    return [pscustomobject]@{ Ok = $true; Code = [int]$r.StatusCode; Body = $r.Content; Type = $r.Headers["Content-Type"]; Raw = $r }
  } catch {
    $code = 0
    if ($_.Exception.Response) { try { $code = [int]$_.Exception.Response.StatusCode } catch {} }
    return [pscustomobject]@{ Ok = $false; Code = $code; Body = ""; Type = ""; Raw = $null }
  }
}

function Extract-JsRefs {
  param([string]$Html)
  $refs = @()
  foreach ($m in [regex]::Matches($Html, '["'']([^"'']*\.js(\?[^"'']*)?)["'']')) {
    $refs += $m.Groups[1].Value
  }
  return ($refs | Select-Object -Unique)
}

function Extract-ApiPaths {
  param([string]$Text)
  $out = @()
  foreach ($m in [regex]::Matches($Text, '["''`](/[A-Za-z0-9_\-/\.]{3,80})["''`]')) {
    $p = $m.Groups[1].Value
    if ($p -notmatch '^/(api|v1|status|config|dashboard|monitor|live|radio|location|links|system|health|version|info|login|auth|session|reboot|restart|power|talkgroup)') { continue }
    if ($p -match '\.(js|css|png|jpg|svg|ico|woff|map)$') { continue }
    $out += $p
  }
  return ($out | Select-Object -Unique)
}

function Score-Path {
  param([string]$P)
  $p = $P.ToLower()
  $s = 0
  if ($p -match "status|dashboard|monitor|live") { $s += 3 }
  if ($p -match "radio|config|setting") { $s += 2 }
  if ($p -match "link|talkgroup|brandmeister|tgif") { $s += 2 }
  if ($p -match "location|position|gps") { $s += 2 }
  if ($p -match "system|health|version|info") { $s += 2 }
  if ($p -match "login|auth|session") { $s += 2 }
  if ($p -match "reboot|restart|power") { $s += 2 }
  if ($p -match "api") { $s += 1 }
  return $s
}

# ---------------------------------------------------------------- 开始
Write-Host ""
Write-Host "==================================================" -ForegroundColor Cyan
Write-Host " Pi-Star MCP 接口探测" -ForegroundColor Cyan
Write-Host " 目标: https://$Host_  (自签证书已放行)" -ForegroundColor Cyan
Write-Host "==================================================" -ForegroundColor Cyan

$base = "https://$Host_"
$cookie = ""

# ---- 1. 首页 ----
Write-Host "`n[1/5] 抓取仪表盘首页 ..." -ForegroundColor Yellow
$root = Get-Page -Url "$base/"
if (-not $root.Ok) {
  Write-Host "  失败: 无法访问 $base (HTTP $($root.Code))" -ForegroundColor Red
  Write-Host "  请确认: 1) 与 Pi-Star 在同一局域网  2) 浏览器能打开该地址" -ForegroundColor Red
  exit 1
}
Write-Host "  HTTP $($root.Code)  Content-Type: $($root.Type)  长度: $($root.Body.Length)" -ForegroundColor Green
$root.Body | Out-File -Encoding utf8 (Join-Path $OutDir "index.html")

# ---- 2. 登录探测 ----
if (-not $NoLogin -and $User -ne "") {
  Write-Host "`n[2/5] 探测登录接口 ..." -ForegroundColor Yellow
  $loginCands = @("/api/login", "/api/auth/login", "/api/v1/login", "/api/v1/auth/login",
                  "/login", "/auth/login", "/api/session", "/api/v1/session")
  $variants = @(
    @{ ct = "application/json"; body = "{`"username`":`"$User`",`"password`":`"$Password`"}" },
    @{ ct = "application/json"; body = "{`"user`":`"$User`",`"pass`":`"$Password`"}" },
    @{ ct = "application/x-www-form-urlencoded"; body = "username=$User&password=$Password" }
  )
  $loginOk = $false
  foreach ($c in $loginCands) {
    foreach ($v in $variants) {
      $r = Get-Page -Url "$base$c" -Method POST -Body $v.body -ContentType $v.ct
      if ($r.Ok -and $r.Raw) {
        $sc = $r.Raw.Headers["Set-Cookie"]
        if ($sc) {
          $cookie = ($sc -split ";")[0]
          Write-Host "  登录成功: $c  ($($v.ct))  Cookie: $cookie" -ForegroundColor Green
          $loginOk = $true
          break
        }
      }
    }
    if ($loginOk) { break }
  }
  if (-not $loginOk) {
    Write-Host "  所有候选登录端点均未获得会话 Cookie" -ForegroundColor Yellow
    Write-Host "  建议: 用浏览器登录后在开发者工具 Network 中复制 Cookie, 在终端网页门户中手动填入" -ForegroundColor Yellow
  }
} else {
  Write-Host "`n[2/5] 跳过登录探测 (未提供 -User/-Password)" -ForegroundColor Yellow
}

# ---- 3. JS bundle ----
Write-Host "`n[3/5] 下载并分析 JS bundle ..." -ForegroundColor Yellow
$all = @()
$all += Extract-ApiPaths -Text $root.Body
$jsRefs = Extract-JsRefs -Html $root.Body
Write-Host "  发现 $($jsRefs.Count) 个 js 引用" -ForegroundColor Gray
$i = 0
foreach ($ref in $jsRefs) {
  if ($i -ge 12) { break }
  $url = if ($ref -match "^https?://") { $ref } else { "$base$ref" }
  $js = Get-Page -Url $url
  if ($js.Ok) {
    $name = "bundle_" + ($i) + ".js"
    $js.Body | Out-File -Encoding utf8 (Join-Path $OutDir $name)
    $found = Extract-ApiPaths -Text $js.Body
    Write-Host ("  {0,-40} HTTP {1}  命中 {2} 条" -f $ref, $js.Code, $found.Count) -ForegroundColor Gray
    $all += $found
  } else {
    Write-Host ("  {0,-40} HTTP {1}" -f $ref, $js.Code) -ForegroundColor DarkGray
  }
  $i++
}

# ---- 4. 汇总并探测 ----
$paths = $all | Select-Object -Unique | Sort-Object
Write-Host "`n[4/5] 候选接口 $($paths.Count) 个, 逐个探测 ..." -ForegroundColor Yellow
$results = @()
foreach ($p in $paths) {
  $r = Get-Page -Url "$base$p" -Cookie $cookie
  $score = Score-Path -Path $p
  $results += [pscustomobject]@{
    Path = $p; Code = $r.Code; Type = $r.Type; Score = $score
    Len = $(if ($r.Ok) { $r.Body.Length } else { 0 })
    JSON = $(if ($r.Ok -and $r.Type -match "json") { $true } else { $false })
  }
}
$sorted = $results | Sort-Object -Property @{Expression = "Score"; Descending = $true}, @{Expression = "Code"; Descending = $true}

Write-Host ""
Write-Host ("{0,-42} {1,-6} {2,-18} {3,-6} {4}" -f "PATH", "HTTP", "CONTENT-TYPE", "SCORE", "JSON") -ForegroundColor Cyan
foreach ($x in $sorted) {
  $c = if ($x.Code -ge 200 -and $x.Code -lt 300) { "Green" } elseif ($x.Code -ge 400) { "DarkGray" } else { "Yellow" }
  Write-Host ("{0,-42} {1,-6} {2,-18} {3,-6} {4}" -f $x.Path, $x.Code, $x.Type, $x.Score, $x.JSON) -ForegroundColor $c
}

# ---- 5. 输出报告与可粘贴片段 ----
$sorted | Export-Csv -Encoding utf8 (Join-Path $OutDir "endpoints.csv")

$header = @"
/* 由 tools/pi_star_probe.ps1 在真实 Pi-Star OS 上生成, 时间为 $(Get-Date -Format "yyyy-MM-dd HH:mm") */
/* 请把下面被注释掉的值按实际探测结果启用, 再在 platformio.ini 里保持 -DBOARD_* 不变 */

/* 角色 -> 实际路径 (探测结果, 需把 VERIFIED_NONE 改成 VERIFIED_PROBE 或 VERIFIED_OK) */
"@
$sorted | ForEach-Object {
  $header += "`n/* $($_.Path)  -> HTTP $($_.Code) $($_.Type) */"
} | Out-Null

$header | Out-File -Encoding utf8 (Join-Path $OutDir "pistar_api_snippet.h")

Write-Host "`n[5/5] 结果已保存:" -ForegroundColor Green
Write-Host "  索引页        : $(Join-Path $OutDir 'index.html')"
Write-Host "  JS bundle     : $(Join-Path $OutDir 'bundle_*.js')"
Write-Host "  接口清单 CSV  : $(Join-Path $OutDir 'endpoints.csv')"
Write-Host "  可粘贴片段    : $(Join-Path $OutDir 'pistar_api_snippet.h')"
Write-Host ""
Write-Host "下一步: 在终端 '系统 → 接口发现' 中绑定接口, 或把 CSV 中的路径填入 include/pistar_api.h" -ForegroundColor Cyan

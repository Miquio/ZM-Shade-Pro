# Generate GB2312 level-1 (GBK 0xB0A1..0xD7F9) pinyin-initial boundary table
# from mozillazg/pinyin-data pinyin.txt.
# Algorithm: per-letter clustering. For each letter, collect all GBK codes whose
# candidate set contains the letter, then take the largest contiguous cluster
# (gap <= 16). Cluster start = section boundary. GB2312 sort quirks (e.g. U+8F9F
# only reads "pi" but sits in the "bi" block) contribute isolated points and do
# not affect the largest cluster. Lookup: last entry whose code <= current code.
# NOTE: keep this file ASCII-only. PS 5.1 mis-parses UTF-8-without-BOM comments.
$ErrorActionPreference = 'Stop'

# pinyin.txt line format: U+554A: a1 # comment-char(s)
$dict = @{}
foreach ($line in [IO.File]::ReadAllLines("$env:TEMP\pinyin.txt", [Text.Encoding]::UTF8)) {
    if ($line -notmatch '^U\+([0-9A-FA-F]+):\s*(\S+)') { continue }
    $cp = [Convert]::ToInt32($Matches[1], 16)
    $first = ($Matches[2] -split ',')[0]
    # tone marks (e.g. a U+0101) are not ASCII; decompose and strip combining marks
    $decomposed = $first.Normalize([Text.NormalizationForm]::FormD)
    $letter = [char]0
    foreach ($c in $decomposed.ToCharArray()) {
        if ([Globalization.CharUnicodeInfo]::GetUnicodeCategory($c) -ne [Globalization.UnicodeCategory]::NonSpacingMark) { $letter = [char]::ToLower($c); break }
    }
    if ($letter -lt 'a' -or $letter -gt 'z') { continue }
    if (-not $dict.ContainsKey($cp)) { $dict[$cp] = [System.Collections.Generic.SortedSet[char]]::new() }
    [void]$dict[$cp].Add($letter)
}

$gbk = [Text.Encoding]::GetEncoding(936,
    [Text.EncoderFallback]::ExceptionFallback, [Text.DecoderFallback]::ExceptionFallback)

# scan level-1 region; keep GBK code (for clustering) + Unicode cp (for dict lookup)
$region = [System.Collections.Generic.List[object]]::new()
$unmapped = 0
$badUnmapped = [System.Collections.Generic.List[string]]::new()
for ($hi = 0xB0; $hi -le 0xD7; $hi++) {
    for ($lo = 0xA1; $lo -le 0xFE; $lo++) {
        try { $ch = $gbk.GetString([byte[]]($hi, $lo)) } catch { continue }
        if ($ch.Length -ne 1) { continue }
        $cp = [int]$ch[0]
        if ($cp -ge 0xE000) { continue }  # GBK PUA tail 0xD7FA..0xD7FE, not level-1
        if (-not $dict.ContainsKey($cp)) { $unmapped++; $badUnmapped.Add((('0x{0:X2}{1:X2}' -f $hi,$lo) + ' U+' + $cp.ToString('X4'))); continue }
        $region.Add([pscustomobject]@{ Gbk = (($hi -shl 8) -bor $lo); Cp = $cp })
    }
}

$gap = 16
$entries = [System.Collections.Generic.List[object]]::new()
$lettersInOrder = [System.Collections.Generic.List[char]]::new()
foreach ($l in [char[]](97..122)) {  # a..z
    $inL = [System.Collections.Generic.List[int]]::new()
    foreach ($r in $region) {
        if ($dict[$r.Cp] -contains $l) { $inL.Add($r.Gbk) }
    }
    if ($inL.Count -eq 0) { continue }  # i/u/v never start a pinyin, no cluster
    # largest contiguous cluster with gap tolerance
    $bestStart = 0; $bestEnd = 0; $bestCount = 0
    $curStart = $inL[0]; $curEnd = $inL[0]; $curCount = 1
    for ($i = 1; $i -lt $inL.Count; $i++) {
        $c = $inL[$i]
        if ($c - $curEnd -le $gap) { $curEnd = $c; $curCount++ }
        else {
            if ($curCount -gt $bestCount) { $bestCount = $curCount; $bestStart = $curStart; $bestEnd = $curEnd }
            $curStart = $c; $curEnd = $c; $curCount = 1
        }
    }
    if ($curCount -gt $bestCount) { $bestCount = $curCount; $bestStart = $curStart; $bestEnd = $curEnd }
    $entries.Add([pscustomobject]@{ Code = $bestStart; End = $bestEnd; Letter = [string]$l; Chars = $bestCount })
    $lettersInOrder.Add($l)
}

# sanity: boundaries must be strictly increasing
$mono = $true; $prevCode = 0
foreach ($e in $entries) {
    if ($e.Code -le $prevCode) { $mono = $false }
    $prevCode = $e.Code
}
$covered = ($entries | Measure-Object -Property Chars -Sum).Sum

$sb = [Text.StringBuilder]::new()
[void]$sb.AppendLine("mapped chars: $($region.Count)   unmapped-in-region: $unmapped   runs: $($entries.Count)   cluster-chars: $covered   monotonic: $mono")
if ($badUnmapped.Count -gt 0) { [void]$sb.AppendLine("unmapped samples: " + (($badUnmapped | Select-Object -First 12) -join ' | ')) }
[void]$sb.AppendLine("letters in order: " + (($lettersInOrder | ForEach-Object { $_ }) -join ''))
[void]$sb.AppendLine("")
[void]$sb.AppendLine("// pinyin initial boundary table (generated from mozillazg/pinyin-data v0.16.1 + GB2312 level-1 order)")
[void]$sb.AppendLine("// lookup: find last entry whose code <= current GBK code")
[void]$sb.AppendLine("static constexpr struct PinyinRun { unsigned short code; char letter; } kPinyinInitialRuns[] = {")
foreach ($e in $entries) {
    $codeHex = ('{0:X4}' -f $e.Code)
    [void]$sb.AppendLine("    { 0x$codeHex, '" + $e.Letter + "' },  // " + $e.Chars + " chars")
}
[void]$sb.AppendLine("};")
[IO.File]::WriteAllText("E:\Qichee\C++\ZM-Shade-Pro\tools\pinyin_table_out.txt", $sb.ToString(), [Text.Encoding]::UTF8)
Write-Host ("mapped=$($region.Count) unmapped=$unmapped runs=$($entries.Count) monotonic=$mono")
Write-Host ("letters: " + (($lettersInOrder | ForEach-Object { $_ }) -join ''))

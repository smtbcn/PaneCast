$header = [System.IO.File]::ReadAllText("src\sender-windows\src\StringsGen.h")
$start = $header.IndexOf("enum class TextKey {")
$end = $header.IndexOf("};", $start)
$enumBody = $header.Substring($start, $end - $start)
$allKeys = [System.Collections.Generic.List[string]]::new()
$m = [System.Text.RegularExpressions.Regex]::Matches($enumBody, "([a-zA-Z0-9_]+),")
foreach ($item in $m) {
    $k = $item.Groups[1].Value
    if ($k -ne "enum" -and $k -ne "class" -and $k -ne "TextKey") {
        $allKeys.Add($k)
    }
}

$tools = Get-ChildItem "src\sender-windows\tools\*.cpp"
$usedKeys = [System.Collections.Generic.HashSet[string]]::new()
foreach ($f in $tools) {
    $text = [System.IO.File]::ReadAllText($f.FullName)
    $m2 = [System.Text.RegularExpressions.Regex]::Matches($text, "TextKey::([a-zA-Z0-9_]+)")
    foreach ($item in $m2) {
        [void]$usedKeys.Add($item.Groups[1].Value)
    }
}

Write-Host "Total Keys in Header: $($allKeys.Count)"
Write-Host "Used Keys: $($usedKeys.Count)"
$missing = @()
foreach ($k in $allKeys) {
    if (-not $usedKeys.Contains($k)) {
        $missing += $k
    }
}
Write-Host "Missing Keys ($($missing.Count)):"
$missing -join ", "

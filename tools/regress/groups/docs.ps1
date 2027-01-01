# Markdown preview (blocks, mathematics, images, links, find), Mermaid diagrams, conversion to and from HTML.
Copy-Item -Recurse (Join-Path $Here 'files') (Path 'docs')
Write-Bytes 'docs\square.png' ([Convert]::FromBase64String('iVBORw0KGgoAAAANSUhEUgAAAAgAAAAICAIAAABLbSncAAAAEklEQVR4nGP4z8CAFWEXHbQSACj/P8Fu7N9hAAAAAElFTkSuQmCC'))
Start-Glance docs "[layout]`nside=4"

Check 'outline' {
  Open 'docs\doc.md'
  (Wait 'view outline state' 'Second part') -replace ' ms=\S+'
}
Check 'blocks of the preview' {
  Do-It 'run markdown.preview'
  $r = Wait 'view markdown state' 'blocks=[1-9].* parsing=0'
  Pick $r @('blocks', 'units', 'partial', 'chars')
  (G 'view markdown blocks') -replace ' [yh]=-?\d+' -replace ' est\b'
}
Check 'images, mathematics, diagrams' {
  Do-It 'view markdown scrollto 100000'
  Do-It 'shot shot.png'
  (Wait 'view markdown images' 'loading|not laid out' -not) -split "`n" | ForEach-Object { $_ -replace ' at \d+,\d+' -replace '(?<=missing )\d+x\d+ ' }
  (G 'view markdown math') -split "`n" | ForEach-Object { $_ -replace ' (w|h|size|base|baseline|scale|em)=\S+' -replace ' asc=\S+' -replace '\d+(\.\d+)?x\d+(\.\d+)?\S*' -replace '\b\d+\.\d+\b(?! )' }
  (Wait 'mermaid blocks' 'pending' -not) -split "`n" | ForEach-Object { $_ -replace ' \d+(\.\d+)?x\d+.*' }
}
Check 'find in the preview' {
  G 'view markdown find needle' | Out-Null
  Pick (Wait 'view markdown findstate' 'busy=0 total=[1-9]') @('open', 'total', 'cur', 'line', 'text')
  Pick (G 'view markdown findnext') @('cur', 'line', 'text')
  Pick (G 'view markdown findopts case') @('case', 'total')
  G "view markdown find `u{4E2D}`u{6587}" | Out-Null
  Pick (Wait 'view markdown findstate' 'busy=0 total=[1-9]') @('total', 'line', 'text')
  Pick (G 'view markdown findclose') @('open')
}
Check 'copy from the preview' {
  Do-It 'view markdown testclip 1' 'view markdown selectall'
  Show (G 'view markdown selmd')
  Show (G 'view markdown copy 10')
}
Check 'a link to a heading of another file' {
  Do-It 'view markdown follow other.md#second-part'
  $r = Wait 'state' '(?m)^tab=\d+\.\d+ \*.*other\.md'; $r -split "`n" | Where-Object { $_ -match '^(tab|TIMEOUT)' }
  Do-It 'run editor.closeAll'
}
Check 'an SVG that would take for ever to draw' {
  $s = '<rect id="a0" width="1" height="1"/>'
  foreach ($i in 1..8) { $s += "<g id=`"a$i`">" + ("<use href=`"#a$($i - 1)`" x=`"1`"/>" * 10) + '</g>' }
  Write-Bytes 'docs\bomb.svg' "<svg xmlns=`"http://www.w3.org/2000/svg`" width=`"20`" height=`"10`"><defs>$s</defs><use href=`"#a8`"/></svg>`n"
  Write-Bytes 'docs\bomb.md' "![many squares](bomb.svg)`n"
  Open 'docs\bomb.md'
  Do-It 'run markdown.preview'
  (Wait 'view markdown images' 'loading|not laid out' -not) -split "`n" | ForEach-Object { $_ -replace ' at \d+,\d+' -replace '(?<=missing )\d+x\d+ ' }
  Do-It 'run editor.closeAll'
  Remove-Item (Path 'docs\bomb.md'), (Path 'docs\bomb.svg')
}
Check 'Mermaid: every kind of diagram, geometry checked' {
  foreach ($f in 'flowchart', 'sequence', 'class', 'state', 'er', 'pie', 'gantt', 'mindmap', 'timeline', 'journey', 'gitgraph', 'error', 'unknown') {
    $p = Path "docs\mermaid\$f.mmd"
    "${f}: " + ((G "mermaid dump $p") -split '\s')[0] + ' ' + (G "mermaid check $p")
  }
}
Check 'Mermaid as SVG' {
  (G "mermaid export $(Path 'docs\mermaid\flowchart.mmd')|$(Path 'out.svg')") -replace '\D\d+\D\d+\D$'
  $x = [xml](Read-Text 'out.svg')
  'texts: ' + ((Select-Xml -Xml $x -XPath '//*[local-name()="text"]' | ForEach-Object { $_.Node.InnerText.Trim() } | Sort-Object) -join ' | ')
}
Check 'Markdown to HTML' {
  (G "mdhtml $(Path 'docs\doc.md') | $(Path 'out.html')") -replace '\d+ ?ms' -replace '\bms=\S+' -replace '\d+ bytes in'
  $h = Read-Text 'out.html'
  $b = [regex]::Match($h, '(?s)<body[^>]*>(.*)</body>').Groups[1].Value
  $b = [regex]::Replace($b, '(?s)<svg.*?</svg>', '<svg/>'); $b = [regex]::Replace($b, 'data:[\w/+-]+;base64,[A-Za-z0-9+/=]+', 'data:...'); $b = [regex]::Replace($b, '(?s)<script.*?</script>', '')
  $b = [regex]::Replace($b, ' style="[^"]*"', ''); $b = [regex]::Replace($b, '\b(width|height)="[\d.]+"', '$1')
  $b.Trim()
}
Check 'HTML to Markdown' {
  (G "htmlmd $(Path 'docs\page.html') | $(Path 'out.md')") -replace '\d+(\.\d+)? ?ms' -replace '\bms=\S+'
  Read-Text 'out.md'
}
Check 'ends' { Stop-Glance }

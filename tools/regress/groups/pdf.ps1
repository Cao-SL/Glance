# PDF files (files\pdf, made by its make.js): text, selection, find, outline, links, passwords, files that cannot be shown.
Copy-Item -Recurse (Join-Path $Here 'files\pdf') (Path 'pdf')
Start-Glance pdf
function Pdf([string]$op) { G "view editor pdf.$op" }
function Drawn { $r = Wait 'view editor pdf.state' 'ready=1 busy=0|ready=0 busy=0 error=(?!none)'; if ($r -like 'TIMEOUT*') { $r } }
function Page-Text([int]$n) { "${n}: " + (Wait "view editor pdf.text $n" '^busy$' -not) }
function Found { Pick (Wait 'view editor pdf.findstate' 'busy=0 total=0|busy=0.* text=\[') @('total', 'cur', 'page', 'shown', 'text') }
function Status { (State '^status=') -replace ' \| (UTF|Git).*' }

Check 'a file with pages' {
  Open 'pdf\book.pdf'
  Drawn
  Pick (Pdf 'state') @('page', 'pages', 'fit', 'marks', 'copy', 'failed')
  "ink: $([double](Pdf 'ink') -gt 0.1)"
}
Check 'the text of its pages' {
  foreach ($n in 1..6) { Do-It "view editor pdf.page $n"; Page-Text $n }
}
Check 'selecting' {
  Do-It 'view editor pdf.page 2' ; Page-Text 2
  "word: $(Pdf 'word 2 12')"          # divided at the end of the line
  "line: $(Pdf 'line 2 3')"
  Do-It 'view editor pdf.select 1 5 1 6'; "one: $(Pdf 'seltext')"
  Do-It 'view editor pdf.page 1' 'view editor pdf.zoom 100'; Drawn; "dragged: $(Pdf 'drag 20 95 900 122')"; "one line: $(Pdf 'drag 20 122 900 122')"; "between two: $(Pdf 'drag 20 126 900 126')"; Do-It 'view editor pdf.zoom auto'
  Do-It 'view editor pdf.zoom page' 'view editor pdf.page 4'; Drawn; "below a column: $(Pdf 'drag 20 20 270 400')"; Do-It 'view editor pdf.zoom auto'
  Do-It 'view editor pdf.testclip 1' 'view editor pdf.select 11 0 12 7' 'view editor pdf.copy'
  "copied: $(Wait 'view editor pdf.copied' '.')"
  Do-It 'view editor pdf.testclip 1' 'view editor pdf.selectall' 'view editor pdf.copy'
  "everything: $((Wait 'view editor pdf.copied' 'Page 12').Length) characters"
}
Check 'find' {
  Do-It 'view editor pdf.page 1' 'view editor pdf.find needle'; Found
  Do-It 'view editor pdf.findnext'; Found
  Do-It 'view editor pdf.findprev' 'view editor pdf.findprev'; Found
  Do-It 'view editor pdf.find NEEDLE case'; Found
  Do-It 'view editor pdf.find need word'; Found
  Do-It 'view editor pdf.find number.1\d regex'; Found
  Do-It 'view editor pdf.find (( regex'; Pick (Pdf 'findstate') @('total', 'bad')
  Do-It 'view editor pdf.find divided at'; Found
  Do-It "view editor pdf.find `u{590D}`u{5236}"; Found     # over the end of a line
  Do-It 'view editor pdf.findclose'; "selected: $(Pdf 'seltext')"
}
Check 'outline' {
  Pdf 'marks'
  (Wait 'view outline state' 'Chapter 2') -replace ' ms=\S+'
}
Check 'links' {
  Do-It 'view editor pdf.page 1'; Page-Text 1; Pdf 'links 1'
  Do-It 'view editor pdf.link 1 0'; Pick (Pdf 'state') @('page')
  Do-It 'run workbench.navigateBack'; Pick (Pdf 'state') @('page')
}
Check 'pages and sizes' {
  Do-It 'goto 7'; Drawn; Pick (Pdf 'state') @('page')
  foreach ($z in '150', 'in', 'out', 'out', 'width', 'page', 'auto') { Do-It "view editor pdf.zoom $z"; "$z -> " + (Pick (Pdf 'state') @('page', 'fit')) }
  Do-It 'view editor pdf.zoom 800'; Drawn; "parts: $([int]((Pick (Pdf 'state') @('parts')) -replace '\D') -gt 0)"
  Do-It 'view editor pdf.zoom auto'
}
Check 'the file changes while it is open' {
  Do-It 'view editor pdf.page 4'
  Copy-Item -Force (Path 'pdf\book2.pdf') (Path 'pdf\book.pdf')
  Pick (Wait 'view editor pdf.state' 'pages=11') @('page', 'pages')
  Write-Bytes 'pdf\book.pdf' '%PDF-1.5'                    # half written: what was read stays
  Pick (Pdf 'state') @('pages')
  Copy-Item -Force (Join-Path $Here 'files\pdf\book.pdf') (Path 'pdf\book.pdf')
  Pick (Wait 'view editor pdf.state' 'pages=12') @('page', 'pages')
}
Check 'a password' {
  Open 'pdf\locked.pdf'; Drawn; Pdf 'state'
  Do-It 'view editor pdf.password wrong'; Wait 'view editor pdf.state' 'busy=0'
  Do-It 'view editor pdf.password open'; Drawn; Page-Text 1
}
Check 'copying not allowed' {
  Open 'pdf\nocopy.pdf'; Drawn; Page-Text 1; Pick (Pdf 'state') @('copy')
  Do-It 'view editor pdf.selectall' 'view editor pdf.testclip 1' 'view editor pdf.copy'; "[$(Pdf 'copied')]"
  Status
}
Check 'pages without text, a form, files that are none' {
  Open 'pdf\scan.pdf'; Drawn; Page-Text 1; "ink: $([double](Pdf 'ink') -gt 5)"
  Do-It 'view editor pdf.find anything'; Found; Status
  Do-It 'view editor pdf.findclose'
  Open 'pdf\form.pdf'; Drawn; "form ink: $([double](Pdf 'ink') -gt 0.1)"
  Open 'pdf\broken.pdf'; Drawn; Pdf 'state'
  Open 'pdf\notpdf.pdf'; State '^tab=.*\*'
}
Check 'the session' {
  Do-It 'run editor.closeAll'
  Open 'pdf\book.pdf'; Drawn
  Do-It 'view editor pdf.zoom 125' 'view editor pdf.page 8'
  Stop-Glance
  Start-Glance pdf -keep
  Wait 'state' '(?m)^tab=0\.0 \*.*book\.pdf' | Out-Null
  Drawn; Pick (Pdf 'state') @('page', 'pages', 'fit')   # (the automatic zoom depends on the screen's scaling)
}
Stop-Glance

# TypeScript and Python: definitions, hover, completion, references, the index. Their libraries come with Glance.
# (without an installed Python, whose own library would answer instead)
Start-Glance '' "[layout]`nside=0" -more @{ GLANCE_TEST_NO_PYTHON = '1' }

Check 'TypeScript: parsing and index' { Open-Sample ts; Parses ts; (G 'lang index state') -split "`n" | Select-Object -First 1 | ForEach-Object { Pick $_ @('files', 'decls') } }
Check 'TypeScript: go to definition' { Question 'goToDefinition' 'main.ts' @('1:pick', '2:Item', '3:pick', '4:one', '4:label', '4:toUpperCase', '5:addEventListener', '5:log', '6:map') }
Check 'TypeScript: type definition, references' {
  Question 'goToTypeDefinition' 'main.ts' @('3:one')
  Question 'findReferences' 'm.ts' @('2:pick', '1:label', '1:id')
}
Check 'TypeScript: hover' { Hover 'main.ts' @('3:one', '4:toUpperCase', '6:names') }
Check 'TypeScript: completion' { Complete 'main.ts' 6 @('one!.', 'up.', 'document.') }
Check 'TypeScript: every name' { All-Definitions 'main.ts'; All-Definitions 'm.ts' }
Check 'TypeScript: overloads in several files of the library' { All-Definitions 'lib.ts' }

Check 'Python: parsing and index' { Open-Sample py; Parses py; (G 'lang index state') -split "`n" | Select-Object -First 1 | ForEach-Object { Pick $_ @('files', 'decls') } }
Check 'Python: go to definition' { Question 'goToDefinition' 'main.py' @('2:Circle', '3:Point', '6:list', '9:area', '14:Circle', '15:describe', '17:name', '18:join', '19:strip', '20:biggest') }
Check 'Python: references, implementations' {
  Question 'findReferences' 'pkg\shapes.py' @('5:Shape', '11:area')
  Question 'goToImplementation' 'pkg\shapes.py' @('5:Shape')
}
Check 'Python: hover' { Hover 'main.py' @('15:describe', '19:strip', '20:biggest', '14:c') }
Check 'Python: completion' { Complete 'main.py' 20 @('c.', 'text.', 'p.', 'os.path. => join exists splitext') }
Check 'Python: what a module only imports is not offered, and is still found' {
  Complete 'names.py' 7 @('os.path. => join sys os', 'os. => path sys', 'pkg.api. => run re Circle sys js Any', 'pkg.plain. => own Circle math annotations')
  All-Definitions 'names.py'
}
Check 'Python: every name' { All-Definitions 'main.py'; All-Definitions 'pkg\shapes.py' }
Check 'index agrees with the files' { G 'lang index verify' | Out-Null; (Wait 'lang index verifyresult' 'running' -not) -replace '\d+(\.\d+)? ?ms' -replace ' ms=\S+' }
Check 'ends' { Stop-Glance }

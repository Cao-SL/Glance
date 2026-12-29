# C# and C++: definitions, hover, completion, references. The libraries are the installed ones (.NET reference
# assemblies; Visual C++ and the Windows SDK): those questions are skipped where they are not installed.
$dotnet = if (Test-Path "$env:ProgramFiles\dotnet\packs\Microsoft.NETCore.App.Ref") { '' } else { 'no .NET SDK' }
Start-Glance '' "[layout]`nside=0"
Check 'C#: parsing and index' { Open-Sample cs; Parses cs; (G 'lang index state') -split "`n" | Select-Object -First 1 | ForEach-Object { Pick $_ @('files', 'decls') } }
Check 'C#: go to definition' { Question 'goToDefinition' 'a.cs' @('13:Total', '13:other#2', '29:_items', '42:list', '45:add', '46:Local', '66:Open#2', '70:pred#2', '38:Count', '40:Name') }
Check 'C#: go to definition in the library' -needs $dotnet { Question 'goToDefinition' 'a.cs' @('29:TryGetValue', '13:CompareTo#2', '23:IDisposable', '25:Dictionary', '34:q', '40:Select', '58:SuppressFinalize', '60:Console', '60:WriteLine', '70:Where') }
Check 'C#: references, implementations' {
  Question 'findReferences' 'a.cs' @('25:_items', '10:Total')
  Question 'goToImplementation' 'a.cs' @('16:IRepo')
}
Check 'C#: hover' -needs $dotnet { Hover 'a.cs' @('29:TryGetValue', '39:list', '40:qty', '60:WriteLine') }
Check 'C#: completion' -needs $dotnet { Complete 'a.cs' 51 @('Console.', 'list.', 'Status.') }
Check 'C#: every name' -needs $dotnet { All-Definitions 'a.cs' }
Check 'C#: records, init, elements of tuples' -needs $dotnet {
  Hover 't.cs' @('20:A', '20:A#2', '20:A#3', '20:Once', '20:Often', '20:Body', '21:Item1', '23:Item3')
  Question 'findReferences' 't.cs' @('21:Item1')
  All-Definitions 't.cs'
}

Check 'C++: parsing and index' { Open-Sample cpp; Parses cpp; (G 'lang index state') -split "`n" | Select-Object -First 1 | ForEach-Object { Pick $_ @('files', 'decls') } }
$sdk = if ((G "lang cpp include $(Path 'cpp') | $(Path 'cpp\a.cpp') | <vector>") -match '^not found|^error') { 'no Visual C++' } else { '' }
Check 'C++: go to definition' { Question 'goToDefinition' 'a.cpp' @('3:a.h', '10:Make', '13:Make', '15:id', '21:items_', '35:Make', '36:Find', '37:Total', '38:MAX_ITEMS', '52:Twice', '52:Area') }
Check 'C++: go to definition in the library' -needs $sdk { Question 'goToDefinition' 'a.cpp' @('1:string', '8:string', '21:push_back', '29:vector', '54:size') }
Check 'C++: references, implementations, types' {
  Question 'findReferences' 'a.cpp' @('7:id', '43:Area')
  Question 'goToImplementation' 'a.cpp' @('43:Area', '41:Shape')
  Question 'goToTypeDefinition' 'a.cpp' @('36:found')
}
Check 'C++: hover' -needs $sdk { Hover 'a.cpp' @('37:Total', '38:MAX_ITEMS', '52:d', '54:size') }
Check 'C++: completion' -needs $sdk { Complete 'a.cpp' 37 @('found->', 'found->name.', 'repo.', 'app::') }
Check 'C++: every name' -needs $sdk { All-Definitions 'a.cpp' }
Check 'C++: namespaces of the library, overloads in several headers' -needs $sdk {
  Question 'goToDefinition' 'lib.cpp' @('4:std', '4:string_literals', '6:max', '8:max', '10:max')
  Hover 'lib.cpp' @('4:string_literals', '6:max')
  All-Definitions 'lib.cpp'
}
Check 'ends' { Stop-Glance }

param([Parameter(ValueFromRemainingArguments = $true)][string[]]$Arguments)

$prefix = (Resolve-Path (Join-Path $PSScriptRoot '..\.cache\android\gpu-install')).Path.Replace('\', '/')
if ($Arguments -contains '--version') { '0.29.2'; exit 0 }
$name = $Arguments | Where-Object { $_ -notmatch '^-' } | Select-Object -Last 1
if ($name -ne 'epoxy') { exit 1 }

if ($Arguments -contains '--exists') { exit 0 }
if ($Arguments -contains '--atleast-version') { exit 0 }
if ($Arguments -contains '--modversion') { '1.5.10'; exit 0 }
if ($Arguments -contains '--variable=epoxy_has_glx') { '0'; exit 0 }
if ($Arguments -contains '--variable=epoxy_has_egl') { '1'; exit 0 }
if ($Arguments -contains '--variable=epoxy_has_wgl') { '0'; exit 0 }
if ($Arguments -match '--variable=') { exit 1 }
if ($Arguments -contains '--cflags') { "-I$prefix/include"; exit 0 }
if ($Arguments -contains '--libs') { "-L$prefix/lib -lepoxy"; exit 0 }
exit 1

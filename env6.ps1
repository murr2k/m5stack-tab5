# Activate the project's ESP-IDF v6.1.1 environment (C:\esp6); v6.1.1 is the
# floor. Use a clean shell: pwsh -NoProfile, then . .\env6.ps1
# Tag v0.1.0 (IDF 5.5.3) builds with C:\Espressif\tools\Microsoft.v5.5.3.PowerShell_profile.ps1.
Remove-Item Env:MSYSTEM -ErrorAction SilentlyContinue   # idf.py refuses Git Bash's MSYSTEM
$env:IDF_COMPONENT_CACHE_PATH = 'C:\esp6\cache\components'
$env:CCACHE_DIR = 'C:\esp6\cache\ccache'
. 'C:\esp6\tools\Microsoft.v6.1.1.PowerShell_profile.ps1'

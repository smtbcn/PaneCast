$shots = @(
  @{ args = "--theme dark --lang tr --shot artifacts/ui-qa/win-dark-tr.bmp"; bmp = "artifacts/ui-qa/win-dark-tr.bmp"; png = "artifacts/ui-qa/win-dark-tr.png" },
  @{ args = "--theme light --lang tr --shot artifacts/ui-qa/win-light-tr.bmp"; bmp = "artifacts/ui-qa/win-light-tr.bmp"; png = "artifacts/ui-qa/win-light-tr.png" },
  @{ args = "--theme dark --lang en --shot artifacts/ui-qa/win-dark-en.bmp"; bmp = "artifacts/ui-qa/win-dark-en.bmp"; png = "artifacts/ui-qa/win-dark-en.png" },
  @{ args = "--tvscreen --shot artifacts/ui-qa/win-tvscreen.bmp"; bmp = "artifacts/ui-qa/win-tvscreen.bmp"; png = "artifacts/ui-qa/win-tvscreen.png" },
  @{ args = "--pinmodal --shot artifacts/ui-qa/win-pinmodal.bmp"; bmp = "artifacts/ui-qa/win-pinmodal.bmp"; png = "artifacts/ui-qa/win-pinmodal.png" },
  @{ args = "--events --shot artifacts/ui-qa/win-events.bmp"; bmp = "artifacts/ui-qa/win-events.bmp"; png = "artifacts/ui-qa/win-events.png" }
)

foreach ($s in $shots) {
    cmd /c ".\artifacts\build\winApp.exe $($s.args)"
    & .\scripts\bmp-to-png.ps1 $s.bmp $s.png
}
Write-Host "All UI QA screenshots generated!"

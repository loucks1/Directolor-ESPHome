# PowerShell script to compile and run the mock tests
# Note: Requires a C++ compiler like g++ in your PATH

$Compiler = "g++"

if (Get-Command $Compiler -ErrorAction SilentlyContinue) {
    Write-Host "Setting up mock include paths..."
    if (!(Test-Path "mocks\esphome\components")) { New-Item -ItemType Directory -Force -Path "mocks\esphome\components" | Out-Null }
    Copy-Item -Path "..\components\directolor_radio" -Destination "mocks\esphome\components\" -Recurse -Force

    Write-Host "Compiling tests..."
    
    $SourceFiles = @(
        "test_directolor_radio.cpp",
        "..\components\directolor_radio\directolor_radio.cpp",
        "..\components\directolor_radio\directolor_packet.cpp",
        "..\components\directolor_radio\payload_queue.cpp",
        "..\components\directolor_cover\directolor_cover.cpp"
    )
    
    $IncludeArgs = "-I.\mocks"
    
    $Command = "$Compiler -std=c++14 -pthread $IncludeArgs " + ($SourceFiles -join " ") + " -o test_runner.exe"
    Invoke-Expression $Command
    
    if ($LASTEXITCODE -eq 0) {
        Write-Host "Compilation successful. Running tests:"
        .\test_runner.exe
    } else {
        Write-Host "Compilation failed."
    }
} else {
    Write-Host "C++ compiler ($Compiler) not found in PATH."
    Write-Host "Please install MinGW/GCC or use a Linux environment to run these tests."
}

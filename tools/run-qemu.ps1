<#
  run-qemu.ps1 - boot a QNX 8.0 image built by mkqnximage under QEMU on Windows.

  mkqnximage's own runimage script targets Linux hosts (bridge networking,
  /dev/urandom). On Windows we start QEMU directly with user-mode networking
  and forward two host ports into the target:
      localhost:<SshPort>  -> target:22   (ssh / scp)
      localhost:<QsilPort> -> target:7700 (qsil host link)

  Usage:
    powershell -File tools/run-qemu.ps1 -VmDir qnx-vm                       # x86_64, ports 2222/7700
    powershell -File tools/run-qemu.ps1 -VmDir qnx-vm-arm -SshPort 2223 -QsilPort 7701
  The architecture is read from the image's options file.
#>
param(
    [Parameter(Mandatory = $true)][string]$VmDir,
    [string]$QemuDir = "C:\Program Files\qemu",
    [int]$SshPort = 2222,
    [int]$QsilPort = 7700,
    [string]$Ram = "1G",
    [int]$Cpus = 2
)
$ErrorActionPreference = "Stop"
$out = Join-Path $VmDir "output"
$opts = Join-Path $out "options"
function Get-Opt($name) {
    $m = Select-String -Path $opts -Pattern "^OPT_${name}='(.*)'" | Select-Object -First 1
    if ($m) { return $m.Matches[0].Groups[1].Value } else { return "" }
}
$arch = Get-Opt "ARCH"
$mac = Get-Opt "MACADDR"
$serialLog = Join-Path $out "qemu-serial.log"
$net = "user,id=net0,hostfwd=tcp:127.0.0.1:${SshPort}-:22,hostfwd=tcp:127.0.0.1:${QsilPort}-:7700"
$disk = Join-Path $out "disk-qemu.vmdk"

if ($arch -eq "aarch64le") {
    $qemu = Join-Path $QemuDir "qemu-system-aarch64.exe"
    # mkqnximage picks versioned machines (virt-4.2 ...) that QEMU 11 no longer
    # ships; the unversioned "virt" machine with the same CPU works.
    $machine = "virt"
    switch (Get-Opt "AARCH64_VERSION") {
        "8.2" { $cpu = "cortex-a76" }
        "9"   { $cpu = "cortex-a710" }
        default { $cpu = "cortex-a57" }
    }
    $qemuArgs = @(
        "-machine", $machine, "-cpu", $cpu, "-smp", "$Cpus", "-m", $Ram,
        "-drive", "file=$disk,if=none,id=drv0", "-device", "virtio-blk-device,drive=drv0",
        "-netdev", $net, "-device", "virtio-net-device,netdev=net0,mac=$mac",
        "-object", "rng-builtin,id=rng0", "-device", "virtio-rng-device,rng=rng0"
    )
} else {
    $qemu = Join-Path $QemuDir "qemu-system-x86_64.exe"
    $qemuArgs = @(
        "-smp", "$Cpus", "-cpu", "max", "-m", $Ram,
        "-drive", "file=$disk,if=ide,id=drv0",
        "-netdev", $net, "-device", "virtio-net-pci,netdev=net0,mac=$mac",
        "-object", "rng-builtin,id=rng0", "-device", "virtio-rng-pci,rng=rng0"
    )
}
$qemuArgs += @(
    "-kernel", (Join-Path $out "ifs.bin"),
    "-display", "none", "-serial", "file:$serialLog",
    "-pidfile", (Join-Path $out "qemu.pid")
)
Write-Host "QEMU ($arch): $qemu $($qemuArgs -join ' ')"
Start-Process -FilePath $qemu -ArgumentList $qemuArgs -WindowStyle Hidden
Write-Host "Booting. Serial console log: $serialLog"
Write-Host "ssh -p $SshPort root@127.0.0.1   |   qsil target: qnx:127.0.0.1:$QsilPort"

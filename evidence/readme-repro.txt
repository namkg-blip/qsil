README "Running on QNX 8.0 (QEMU)" steps 3-4, re-run from an empty folder on 2026-11-29 (Windows 11, QNX SDP 8.0.6, QEMU 11.1.0):

> ssh-keygen -t ed25519 -N "" -f vm_key
> mkdir qnx-vm && cd qnx-vm
> mkqnximage --type=qemu --arch=x86_64 --root=yes --hostname=qsil-target --ssh-ident=../vm_key.pub
  (exit code 0; output/ contains ifs.bin, disk-qemu, disk-qemu.vmdk)
> powershell -File tools\run-qemu.ps1 -VmDir qnx-vm -SshPort 2224 -QsilPort 7703
> ssh -i vm_key -c aes128-ctr -o MACs=hmac-sha2-256 -p 2224 root@127.0.0.1 uname -a
QNX qsil-target 8.0.0 2026/10/30-09:10:05EDT x86pc x86_64

Note found while reproducing: inside mkqnximage (a bash script) a Windows path such as ..\vm_key.pub loses its backslash ("--ssh-ident refers to non-existent file: ..vm_key.pub"). Use forward slashes.

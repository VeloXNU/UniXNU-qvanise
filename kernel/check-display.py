"""Detect the retired NT01 root-authentication HUD in the kernel actually being wrapped."""
import subprocess
import sys

path = "::/EFI/UniXNU/Payloads/kernel.macho"
kernel = subprocess.check_output(["mtype", "-i", sys.argv[1], path])
if kernel[:4] != bytes.fromhex("cffaedfe"):
    sys.exit(f"Expected an arm64 Mach-O kernel in {path}")
if b"XNU  ROOTAUTH RETURN\0" in kernel and b"XNU MSGBUF\0" in kernel:
    sys.exit("This KC contains the retired NT01 root-authentication display. Apply kernel/rootauth-screen.patch to the board stage and rebuild.")

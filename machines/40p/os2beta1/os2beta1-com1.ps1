# SPDX-License-Identifier: GPL-2.0-or-later
# the OS/2 Beta 1 bootloader auto-boots after a short countdown on COM1, so
# nothing is sent to it (answering its "Press ENTER" early would enter the
# interactive manual mode and stall). The beta kernel can stop at its db>
# debugger on COM1 (the vm_map.c wiring assertion, benign - see install.md):
# every db> gets a c to continue. The CD's BOOT.CFG points the disk at
# devices/scsi06 and the CD at devices/scsi03, hence hd0 on scsi-id 6 and cd0
# on scsi-id 3 in the run/install scripts. The Blast utility's questions are on
# the screen/keyboard, not COM1.
$enc = [Text.Encoding]::GetEncoding(28591)
while ($true) {
    try { $c = New-Object Net.Sockets.TcpClient('127.0.0.1', 4556); break } catch { Start-Sleep -Milliseconds 200 }
}
$s = $c.GetStream()
$rd = New-Object byte[] 4096
$buf = ''

function Pump {
    if ($c.Client.Poll(0, 'SelectRead') -and $c.Available -eq 0) { exit }
    while ($s.DataAvailable) {
        $n = $s.Read($rd, 0, $rd.Length)
        $script:buf += $enc.GetString($rd, 0, $n)
    }
    if ($script:buf.Length -gt 8192) { $script:buf = $script:buf.Substring($script:buf.Length - 4096) }
}

while ($true) {
    Pump
    if ($buf.Contains('db>')) {
        $b = $enc.GetBytes("c`n")   # continue past the assertion
        $s.Write($b, 0, $b.Length)
        Start-Sleep -Seconds 2
        $buf = ''
    }
    Start-Sleep -Milliseconds 100
}

This is a modded version of the original GitHub (HeitorSpectre/Virtual-Toy-Pad), can be found here: https://github.com/HeitorSpectre/Virtual-Toy-Pad

This is a personal project, made purely so that it can work with my European version of the game, and I am hosting it to help anyone else who has a European version, or any other region version of the game. It is not intending on anything else besides that.

This project adds a bunch of technology into the project:

1. Expanded support beyond just the US build (CUSA00935) to include European builds (CUSA01176).
Added a fallback mechanism that scans unknown regions by matching the Toy Pad's USB Vendor/Product ID (VID/PID). Other region versions of the game were not tested, use at your own risk.

2. Replaced static signature checks with a dynamic multi-pattern AoB scanner.

3. Added an executable code cave finder and dynamic GOT delta calculator.

4. Shifted the default menu activation shortcut from L3+R3 to holding down on L1+R1, which can be changed if you wish.

5. implemented an automatic config migration routine to seamlessly update older user configuration files on startup. (Not tested)

6. Added validation checks for GOT alignments and PadReadState matching before applying import redirects.

7. Integrated a live USB sniffer ring dumper that continuously captures and logs real vs. virtual USB command traffic to /data/ldmod/usb_sniff.log for troubleshooting desyncs.


Disclaimer
This is an unofficial, personal modification. It is not affiliated with or endorsed by the original repository maintainers. Use at your own risk.

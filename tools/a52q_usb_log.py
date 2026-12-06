#!/usr/bin/env python3
"""Receive the A52 kernel console sent over USB networking (V86, a52q_usb.c).

  python tools/a52q_usb_log.py [OUT.txt]

The phone sends its kernel message buffer as UDP datagrams to its gateway
(default 192.168.137.1, Windows Internet Connection Sharing) port 5140, every
200 ms once the host has selected the NCM data interface. On Windows:
share the PC's Internet connection to the new "Ethernet" adapter of the phone
(or give that adapter 192.168.137.1/24 by hand), allow UDP 5140 in the
firewall, then run this. Prints and appends everything to OUT.txt.
"""
import socket
import sys


def main():
    out = open(sys.argv[1] if len(sys.argv) > 1 else 'a52q-usb-log.txt', 'ab')
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(('0.0.0.0', 5140))
    print('listening on UDP 5140', flush=True)
    while True:
        data, _ = s.recvfrom(2048)
        out.write(data)
        out.flush()
        sys.stdout.write(data.decode('utf-8', 'replace'))
        sys.stdout.flush()


if __name__ == '__main__':
    main()

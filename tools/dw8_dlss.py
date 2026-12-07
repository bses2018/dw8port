#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Downloads NVIDIA's DLSS runtime for the launcher's "Install DLSS from NVIDIA..." button, after
the player accepted NVIDIA's license there. A separate process, as the CTR port's
scripts/components.py: inside the launcher's own process the same download ran at ~10 KB/s on
a test PC while every other program got it in a second.

  python tools/dw8_dlss.py --get URL DEST SHA256 SIZE [--get ...] [--cancel FILE]

Each file comes only from the URL given (NVIDIA's repository, pinned by the launcher), goes
through DEST.part and is kept only when its size and SHA-256 match. Output, one line each:
  @progress BYTES      bytes received so far (all files)
  @error TEXT          why it stopped (exit code 1); nothing is left behind
A file named by --cancel stops the download when it appears.
"""
import argparse
import hashlib
import os
import sys
import time
import urllib.request

USER_AGENT = 'dw8port-launcher'
TRIES = 3


class Cancelled(Exception):
    pass


def fetch(url, dest, sha256, size, cancel, base):
    part = dest + '.part'
    h, done, last = hashlib.sha256(), 0, 0.0
    request = urllib.request.Request(url, headers={'User-Agent': USER_AGENT})
    try:
        with urllib.request.urlopen(request, timeout=30) as reply, open(part, 'wb') as out:
            while True:
                if cancel and os.path.exists(cancel):
                    raise Cancelled()
                block = reply.read(1 << 20)
                if not block:
                    break
                out.write(block)
                h.update(block)
                done += len(block)
                now = time.monotonic()
                if now - last >= 0.2:
                    last = now
                    print(f'@progress {base + done}', flush=True)
                if done > size:
                    break
        if done != size or h.hexdigest() != sha256:
            raise ValueError(f"the file does not match NVIDIA's release ({done} bytes, "
                             f'SHA-256 {h.hexdigest()[:16]}...)')
        os.replace(part, dest)
    except BaseException:
        try:
            os.remove(part)
        except OSError:
            pass
        raise
    print(f'@progress {base + done}', flush=True)
    return done


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--get', nargs=4, action='append', required=True, metavar=('URL', 'DEST', 'SHA256', 'SIZE'))
    p.add_argument('--cancel')
    a = p.parse_args()
    base = 0
    for url, dest, sha256, size in a.get:
        if not url.startswith('https://'):
            print('@error not an https address', flush=True)
            return 1
        name = os.path.basename(dest)
        for attempt in range(1, TRIES + 1):
            try:
                base += fetch(url, dest, sha256.lower(), int(size), a.cancel, base)
                break
            except Cancelled:
                print('@error cancelled', flush=True)
                return 1
            except ValueError as e:  # a wrong file: another try gets the same one
                print(f'@error {name}: {e}: not installed', flush=True)
                return 1
            except OSError as e:
                if attempt == TRIES:
                    print(f'@error {name}: {e} (tried {TRIES} times)', flush=True)
                    return 1
                print(f'@progress {base}', flush=True)
                time.sleep(2)
    return 0


if __name__ == '__main__':
    sys.exit(main())

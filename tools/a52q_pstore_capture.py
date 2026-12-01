"""Read-only recovery evidence capture. Missing console is a result, not a log.

Never deletes pstore, reboots, or writes device storage. Output must be a new host
directory. Fallback logs do not establish provenance without the trial nonce.
"""
from pathlib import Path
import argparse,hashlib,json,re,subprocess,zlib


def capture(adb, out, *, nonce=None, fallbacks=True):
    adb=Path(adb);out=Path(out)
    def run(command):
        return subprocess.check_output([str(adb),'exec-out',command],timeout=30)
    if subprocess.check_output([str(adb),'get-state'],text=True,timeout=15).strip()!='recovery':
        raise RuntimeError('exactly one recovery device required')
    out.mkdir(parents=True,exist_ok=False)
    report=dict(console_available=False,expected_nonce=nonce,files=[],errors={},
                scope='host evidence only; no device writes/deletion/reboot; absence is not boot failure')
    try:
        listing=run('ls -1 /sys/fs/pstore')
        (out/'pstore-listing.txt').write_bytes(listing)
        names=[s for s in listing.decode('ascii',errors='replace').splitlines()
               if re.fullmatch(r'(console|dmesg|pmsg|ftrace)-ramoops-[0-9]+',s)]
        names.sort(key=lambda s:(not s.startswith('console-'),s))
        sources=[('/sys/fs/pstore/'+name,name) for name in names]
        if fallbacks:
            sources += [('/proc/last_kmsg','samsung-last-kmsg.bin'),
                        ('/tmp/recovery.log','twrp-recovery.log')]
        for source,name in sources:
            try:
                data=run('cat '+source)
                if data.startswith(('cat: '+source+':').encode()):
                    raise OSError('remote file disappeared or is unreadable')
                if len(data)>16<<20:raise ValueError('unexpectedly large log')
                (out/name).write_bytes(data)
                valid=set()
                for m in re.finditer(rb'A52OBS1 ([ -~]+) ([0-9a-f]{8})\r?\n',data):
                    if zlib.crc32(m[1])!=int(m[2],16):continue
                    parts=m[1].split(b'/',3)
                    if len(parts)!=4 or not re.fullmatch(rb'[0-9a-f]{16}',parts[0]):continue
                    if nonce is None or int(parts[0],16)!=nonce:continue
                    valid.add(m[1].decode())
                report['files'].append(dict(source=source,file=name,bytes=len(data),
                    sha256=hashlib.sha256(data).hexdigest(),current_nonce_observers=sorted(valid)))
                if name.startswith('console-') and data and not report['console_available']:
                    (out/'console.txt').write_bytes(data)
                    report['console_available']=True
            except (OSError,ValueError,subprocess.SubprocessError) as error:
                report['errors'][source]=type(error).__name__
    except (OSError,subprocess.SubprocessError) as error:
        report['errors']['pstore-listing']=type(error).__name__
    finally:
        (out/'capture.json').write_text(json.dumps(report,indent=2)+'\n')
    return report


if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--adb',type=Path,required=True);p.add_argument('--out',type=Path,required=True)
    p.add_argument('--nonce',type=lambda x:int(x,0));p.add_argument('--no-fallbacks',action='store_true')
    a=p.parse_args();result=capture(a.adb,a.out,nonce=a.nonce,fallbacks=not a.no_fallbacks)
    print(json.dumps({k:v for k,v in result.items() if k!='files'},indent=2))

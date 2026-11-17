"""Build the dedicated adaptive ambient PAK; preserve supplied FLAC bytes."""
from pathlib import Path
import argparse, struct, hashlib, json
IDS = ('critical','panic','fear','tense','uneasy','calm','triumphant','heroic','divine')
def build(source, output):
    entries=[]; data=bytearray(b'PACK'+b'\0'*8)
    for key in IDS:
        name=f'music/q2prox/health_ambient/ha_{key}.flac'
        raw=(source/f'ha_{key}.flac').read_bytes()
        if raw[:4]!=b'fLaC': raise ValueError(f'Not FLAC: {name}')
        entries.append((name,len(data),len(raw),hashlib.sha256(raw).hexdigest()))
        data.extend(raw)
    directory=len(data)
    for name,offset,size,_ in entries:
        data.extend(struct.pack('<56sii',name.encode('ascii'),offset,size))
    struct.pack_into('<ii',data,4,directory,len(entries)*64)
    output.parent.mkdir(parents=True,exist_ok=True)
    if not output.exists() or output.read_bytes()!=data:
        temp=output.with_suffix('.pak.tmp');temp.write_bytes(data);temp.replace(output)
    check=output.read_bytes()
    for name,offset,size,digest in entries:
        assert hashlib.sha256(check[offset:offset+size]).hexdigest()==digest
    print(json.dumps({'pak':str(output),'tracks':len(entries),'bytes':len(check),'sha256':hashlib.sha256(check).hexdigest()}))
if __name__=='__main__':
    p=argparse.ArgumentParser();p.add_argument('--source',type=Path,required=True);p.add_argument('--output',type=Path,required=True)
    a=p.parse_args();build(a.source,a.output)

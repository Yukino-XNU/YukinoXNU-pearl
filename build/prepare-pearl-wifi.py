#!/usr/bin/env python3
"""Bundle exactly the original device's SOC7 b_t ROM/RAM files, hash pinned."""
from pathlib import Path
import argparse,hashlib,json,struct
ROOT=Path(__file__).resolve().parents[1]
FILES=[('soc7_0_ram_wmmcu_1b_t_1_hdr.bin',479640,'c9e14422da83336492820db1a61f61227b94b6eb1e3ffcd02fc6bf70742bb6ad'),
       ('WIFI_RAM_CODE_soc7_0_1b_t_1.bin',1203356,'791befa0c6350469a0baf206cedd22be79bcdaa83290b9614f6910f96657a6bd')]
def bundle(directory):
    data=bytearray(128);data[:8]=b'PWLFW001';struct.pack_into('<II',data,8,1,2)
    manifest=[]
    for i,(name,size,digest) in enumerate(FILES):
        raw=(directory/name).read_bytes()
        if len(raw)!=size or hashlib.sha256(raw).hexdigest()!=digest:raise ValueError('unexpected original firmware: '+name)
        data+=bytes(-len(data)%16);off=len(data);data+=raw
        struct.pack_into('<IIII32s',data,32+48*i,i+1,off,size,0,bytes.fromhex(digest))
        manifest.append(dict(name=name,bytes=size,sha256=digest,offset=off))
    struct.pack_into('<I',data,16,len(data));return bytes(data),manifest
def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--firmware',type=Path,default=ROOT/'out/pearl/wifi-reference/android-device/firmware')
    p.add_argument('--output',type=Path,default=ROOT/'out/pearl/firmware/pearl-wifi.bin');a=p.parse_args()
    data,files=bundle(a.firmware);a.output.parent.mkdir(parents=True,exist_ok=True);a.output.write_bytes(data)
    a.output.with_suffix('.json').write_text(json.dumps({'files':files,'bytes':len(data),'sha256':hashlib.sha256(data).hexdigest(),'calibration_included':False,'firmware_boot_verified':False},indent=2)+'\n')
    print(f'Pearl Wi-Fi ROM/RAM bundle: {len(data)} bytes')
if __name__=='__main__':main()

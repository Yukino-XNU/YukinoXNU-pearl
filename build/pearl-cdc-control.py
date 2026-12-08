#!/usr/bin/env python3
"""Control only Pearl's CDC device through EP0, keeping its serial reader open."""
import argparse
import ctypes
import json
import os
from pathlib import Path
import time
import zlib
import struct


class Transfer(ctypes.Structure):
    _fields_=[('request_type',ctypes.c_uint8),('request',ctypes.c_uint8),
              ('value',ctypes.c_uint16),('index',ctypes.c_uint16),
              ('length',ctypes.c_uint16),('timeout',ctypes.c_uint32),
              ('data',ctypes.c_void_p)]


def find_device():
    matches=[]
    identity={'idVendor':'1d6b','idProduct':'0104','manufacturer':'MediaTek',
              'product':'Pearl XNU Serial','serial':'0001'}
    for node in Path('/sys/bus/usb/devices').glob('*'):
        try:
            if all((node/key).read_text().strip()==value for key,value in identity.items()):
                bus=int((node/'busnum').read_text());device=int((node/'devnum').read_text())
                matches.append(Path(f'/dev/bus/usb/{bus:03}/{device:03}'))
        except (OSError,ValueError):
            continue
    if not matches:
        # Apple-mode test image: same EP0 vendor protocol, Apple VID/PID.
        for node in Path('/sys/bus/usb/devices').glob('*'):
            try:
                if (node/'idVendor').read_text().strip()=='05ac' and \
                   (node/'idProduct').read_text().strip()=='12a8':
                    bus=int((node/'busnum').read_text())
                    device=int((node/'devnum').read_text())
                    matches.append(Path(f'/dev/bus/usb/{bus:03}/{device:03}'))
            except (OSError,ValueError):
                continue
    if len(matches)!=1:
        raise RuntimeError(f'expected one Pearl device, found {len(matches)}')
    return matches[0]


def transfer(fd,request_type,request,data,*,index=0,limit=512):
    incoming=bool(request_type&0x80)
    buf=ctypes.create_string_buffer(limit) if incoming else ctypes.create_string_buffer(data,len(data))
    command=Transfer(request_type,request,0x504c,index,len(buf),2000,ctypes.addressof(buf))
    # Linux USBDEVFS_CONTROL uses sizeof(struct usbdevfs_ctrltransfer).
    ioctl_number=(3<<30)|(ctypes.sizeof(Transfer)<<16)|(ord('U')<<8)
    libc=ctypes.CDLL(None,use_errno=True)
    libc.ioctl.argtypes=[ctypes.c_int,ctypes.c_ulong,ctypes.c_void_p]
    libc.ioctl.restype=ctypes.c_int
    n=libc.ioctl(fd,ioctl_number,ctypes.byref(command))
    if n<0:
        error=ctypes.get_errno()
        raise OSError(error,os.strerror(error))
    if not incoming and n!=len(data):
        raise RuntimeError('control request was only partially transferred')
    return buf.raw[:n]


def decode(data):
    line=data.rstrip(b'\n')
    body,crc=line.rsplit(b' ',1)
    if len(crc)!=8 or int(crc,16)!=zlib.crc32(body):
        raise ValueError('invalid control reply CRC')
    fields=body.decode('ascii').split(' ')
    if len(fields)<5 or fields[0]!='SXNU1R' or len(fields[1])!=16 or len(fields[2])!=8:
        raise ValueError('invalid control reply frame')
    detail=dict(field.split('=',1) for field in fields[5:] if '=' in field)
    return {'session':int(fields[1],16),'seq':int(fields[2],16),
            'verb':fields[3],'status':fields[4],
            'detail':' '.join(fields[5:-1]),**detail}


def encode(session,seq,verb,arg=''):
    body=f'SXNU1 {session:016x} {seq:08x} {verb}'.encode('ascii')
    if arg:
        body+=b' '+arg.encode('ascii')
    frame=body+b' '+f'{zlib.crc32(body):08x}'.encode('ascii')+b'\n'
    if len(frame)>128:
        raise ValueError('control request exceeds frame limit')
    return frame

def screenshot_png(data,width,height,format='rgb565le'):
    channels=3 if format=='rgb888' else 2
    if format not in ('rgb888','rgb565le') or not 0<width<=1440 or not 0<height<=3200 or len(data)!=width*height*channels:
        raise ValueError('invalid screenshot geometry')
    rows=bytearray()
    for y in range(height):
        rows.append(0)
        if format=='rgb888':rows.extend(data[y*width*3:(y+1)*width*3]);continue
        for x in range(width):
            at=(y*width+x)*2;pixel=data[at]|(data[at+1]<<8)
            rows.extend((((pixel>>11)*255+15)//31,(((pixel>>5)&63)*255+31)//63,((pixel&31)*255+15)//31))
    def chunk(kind,payload):
        body=kind+payload
        return struct.pack('>I',len(payload))+body+struct.pack('>I',zlib.crc32(body))
    return b'\x89PNG\r\n\x1a\n'+chunk(b'IHDR',struct.pack('>IIBBBBB',width,height,8,2,0,0,0))+chunk(b'IDAT',zlib.compress(rows))+chunk(b'IEND',b'')

def download_screenshot(transact,read_image=None,input_layer=None):
    first=transact('SCREENSHOT') if input_layer is None else transact('SCREENSHOT',f'input{input_layer}')
    if first.get('state')!='queued' or first.get('format') not in ('rgb565le','rgb888z'):
        raise RuntimeError('screenshot was not queued')
    data=bytearray();metadata=None;deadline=time.monotonic()+90
    while time.monotonic()<deadline:
        reply=transact('SHOTNEXT')
        if reply.get('state')=='pending':time.sleep(0.02);continue
        if reply.get('state')!='ready':raise RuntimeError('screenshot capture failed')
        if first['format']=='rgb888z':
            if read_image is None or reply.get('format')!='rgb888z' or int(reply['block'])!=4096:
                raise ValueError('compressed image transport unavailable')
            current={key:int(reply[key],16 if key in ('image_crc','raw_crc') else 10) for key in ('width','height','total','raw','off','image_crc','raw_crc')}
            w,h,total=current['width'],current['height'],current['total']
            if not 0<w<=1440 or not 0<h<=3200 or current['raw']!=w*h*3 or not 0<total<=current['raw']+current['raw']//1000+64:
                raise ValueError('invalid native image geometry/size')
            compressed=bytearray()
            for block in range((total+4095)//4096):
                if time.monotonic()>deadline:raise TimeoutError('screenshot transfer exceeded 90s')
                payload=read_image(block)
                if len(payload)!=min(4096,total-len(compressed)):raise ValueError('native image block length mismatch')
                compressed.extend(payload)
            if zlib.crc32(compressed)!=current['image_crc']:raise ValueError('compressed image checksum mismatch')
            decoder=zlib.decompressobj();raw=decoder.decompress(compressed,current['raw']+1)
            if len(raw)!=current['raw'] or not decoder.eof or decoder.unused_data or decoder.unconsumed_tail or zlib.crc32(raw)!=current['raw_crc']:
                raise ValueError('native image decompression/checksum mismatch')
            current['format']='rgb888';return raw,current
        current={key:int(reply[key],16 if key=='image_crc' else 10) for key in ('width','height','total','off','image_crc')}
        if metadata is None:metadata=current
        if metadata!=current or not 0<current['width']<=192 or not 0<current['height']<=768 or current['total']!=current['width']*current['height']*2:
            raise ValueError('screenshot metadata changed or is invalid')
        payload=bytes.fromhex(reply['data'])
        if int(reply['offset'])!=len(data) or len(payload)>160 or len(data)+len(payload)>current['total']:
            raise ValueError('screenshot offset/length mismatch')
        data.extend(payload)
        if reply.get('done')=='1':
            if len(data)!=current['total'] or zlib.crc32(data)!=current['image_crc']:
                raise ValueError('screenshot checksum/size mismatch')
            metadata['format']='rgb565le';return bytes(data),metadata
        if not payload:raise ValueError('screenshot made no progress')
    raise TimeoutError('screenshot transfer exceeded 90s')


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('command',choices=['hello','ping','status','reboot','screenshot','diag',
        'bootargs','version','uptime','stat','readfile','flipnow','debugger','sysctl','dispregs','panicdump'],default='status',nargs='?')
    parser.add_argument('args',nargs='*',help='arguments for STAT, READFILE, SYSCTL, PANICDUMP or DISPREGS pace')
    parser.add_argument('--output',type=Path,help='PNG destination for screenshot; existing files are refused')
    parser.add_argument('--input-layer',type=int,choices=range(4),
                        help='diagnostic screenshot of native BGRA compositor input (may delay presentation)')
    args=parser.parse_args()
    if args.input_layer is not None and args.command!='screenshot':
        parser.error('--input-layer requires screenshot')
    device=find_device()
    fd=os.open(device,os.O_RDWR|os.O_CLOEXEC)
    try:
        initial=decode(transfer(fd,0xc0,0x50,None))
        session=initial['session']
        last=int(initial.get('last_seq',initial['seq']))
        def transact(verb,arg=''):
            nonlocal last
            seq=0 if verb=='HELLO' else last+1
            frame=encode(0 if verb=='HELLO' else session,seq,verb,arg)
            # Commands are sent exactly once; a timeout is not retried.
            transfer(fd,0x40,0x51,frame)
            time.sleep(0.02)
            reply=decode(transfer(fd,0xc0,0x50,None))
            if reply['session']!=session or reply['seq']!=seq or reply['verb']!=verb:
                raise RuntimeError('control response does not match this request')
            if reply['status']!='OK':raise RuntimeError('control refused: '+reply.get('state','unknown'))
            if seq:last=seq
            return reply
        if args.command=='diag':
            reply=transact('DIAG')
            print(reply.get('detail',''))
            return
        if args.command=='screenshot':
            output=args.output or Path('pearl-screen-'+time.strftime('%Y%m%d-%H%M%S')+'.png')
            if output.exists():raise FileExistsError(output)
            raw,metadata=download_screenshot(transact,lambda block:transfer(fd,0xc0,0x52,None,index=block,limit=4096),args.input_layer)
            if args.input_layer is not None:metadata['input_layer']=args.input_layer
            png=screenshot_png(raw,metadata['width'],metadata['height'],metadata['format'])
            output.parent.mkdir(parents=True,exist_ok=True)
            with output.open('xb') as capture:capture.write(png)
            print(json.dumps({'device':str(device),'image':str(output.resolve()),**metadata},indent=2))
        elif args.command in ('stat','readfile','sysctl','panicdump','dispregs'):
            if args.command=='readfile' or (args.command=='panicdump' and args.args[:1]==['log']):
                if len(args.args)!=3:
                    parser.error('expected PATH OFFSET LENGTH or panicdump log OFFSET LENGTH (length 1..128)')
                path=args.args[0]
                try:
                    off=int(args.args[1],0); length=int(args.args[2],0)
                except ValueError:
                    parser.error('offset and length must be decimal or 0x-prefixed')
                if not 1<=length<=128:
                    parser.error('length must be 1..128 bytes')
                arg=f'{path} {off:x} {length:x}'
            else:
                if args.command=='sysctl' and args.args!=['hw.memsize']:
                    parser.error('SYSCTL supports hw.memsize')
                if args.command=='panicdump' and args.args not in ([],['info']):
                    parser.error('PANICDUMP supports info or log OFFSET LENGTH')
                if args.command=='dispregs' and args.args not in ([],['pace']):
                    parser.error('DISPREGS supports pace or no arguments')
                arg=' '.join(args.args)
            reply=transact(args.command.upper(),arg)
            if args.command in ('readfile','panicdump') and 'data' in reply:
                raw=bytes.fromhex(reply['data'])
                reply['hex']=reply['data']
                reply['ascii']=''.join(chr(b) if 32<=b<127 else '.' for b in raw)
                del reply['data']
            print(json.dumps({'device':str(device),**reply},indent=2))
        elif args.command in ('bootargs','version','uptime','flipnow'):
            reply=transact(args.command.upper())
            print(json.dumps({'device':str(device),**reply},indent=2))
        else:
            reply=transact(args.command.upper())
            print(json.dumps({'device':str(device),**reply},indent=2))
    finally:
        os.close(fd)


if __name__=='__main__':
    main()

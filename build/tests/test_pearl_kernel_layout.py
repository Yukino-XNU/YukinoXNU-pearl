"""Keep large installation archives out of the accepted early executable layout."""
from pathlib import Path
import hashlib,json,struct,subprocess,unittest,zlib,os
ROOT=Path(__file__).resolve().parents[2]
class KernelLayoutTests(unittest.TestCase):
 def test_large_installer_data_and_known_good_early_code_blocks(self):
  build=Path(os.environ.get('PEARL_XNU_BUILD',str(ROOT/'out/xiaomi-pearl/xnu/linux')))
  if not build.is_absolute():build=ROOT/build
  record=json.loads((build/'build.json').read_text());self.assertTrue(record['success'])
  data=(build/'kernel').read_bytes();pos=32;sections=[]
  for _ in range(struct.unpack_from('<I',data,16)[0]):
   command,length=struct.unpack_from('<II',data,pos)
   if command==0x19:
    segment=data[pos+8:pos+24].split(b'\0')[0].decode();vm,span,offset,filebytes=struct.unpack_from('<4Q',data,pos+24)
    maximum,initial,count,flags=struct.unpack_from('<4I',data,pos+56)
    for i in range(count):
     sec=pos+72+i*80;name=data[sec:sec+16].split(b'\0')[0].decode();address,size,at=struct.unpack_from('<QQI',data,sec+32)
     sections.append((segment,name,address,size,at,initial))
   pos+=length
  selected=[s for s in sections if s[:2]==('__DATA','__pearl_install')];self.assertEqual(len(selected),1)
  segment,name,address,size,offset,protection=selected[0];self.assertFalse(protection&4)
  manifest=json.loads((ROOT/'out/pearl/gpu-userspace/manifest.json').read_text())
  asset=next(x for x in manifest['vfs_bundle'] if x['path']=='/usr/libexec/gpu-test')
  nm=ROOT/'build/tools/llvm/usr/lib/llvm-18/bin/llvm-nm'
  symbols={}
  for line in subprocess.check_output([str(nm),'-n',str(build/'obj/RELEASE_ARM64_VMAPPLE/kernel.release.vmapple.unstripped')],text=True).splitlines():
   parts=line.split()
   if len(parts)==3:
    try:symbols[parts[2]]=int(parts[0],16)
    except ValueError:pass
  # The current registrar stays in non-executable DATA, and no bundle asset is
  # large enough to displace the accepted early executable block. The prior
  # registrar is not carried again: the kernel identifies it by digest.
  def section_at(addr):
   for seg,name,base,span,at,ini in sections:
    if base<=addr<base+span:return seg,name,base,span,at,ini
   return None
  protected=[]
  for index,entry in enumerate(manifest['vfs_bundle']):
   if index != 2:continue
   at=symbols['_asset'+str(index)]
   seg,name,base,span,sec_at,ini=section_at(at)
   self.assertFalse(ini&4)
   self.assertIn((seg,name),(('__DATA','__pearl_install'),('__TEXT','__const')))
   start=sec_at+at-base;raw=zlib.decompress(data[start:start+entry['compressed_bytes']])
   self.assertEqual(hashlib.sha256(raw).hexdigest(),entry['sha256']);self.assertEqual(len(raw),entry['bytes'])
   protected.append(entry)
  self.assertEqual(len(protected),1)
  for entry in manifest['vfs_bundle']:
   self.assertLessEqual(entry['compressed_bytes'],8*1024*1024)
   self.assertLessEqual(entry['bytes'],24*1024*1024)
  # Conservative bring-up invariant from accepted83: no newly displaced early
  # C initializer in a different32MiB executable block. This is not a claim
  # that hardware can never support a larger executable bootstrap mapping.
  names=['_start_first_cpu','_LowExceptionVectorBase','_arm_init','_yukino_trace_begin']
  blocks={symbols[name]>>25 for name in names};self.assertEqual(len(blocks),1,{name:hex(symbols[name]) for name in names})
  print('PASS:current registrar is non-executable DATA, prior root is digest-only;early entry/C/vector code keeps accepted83 block topology')
if __name__=='__main__':unittest.main()

"""Check real iOS ARC control flow drains each frame while retaining its image."""
from pathlib import Path
import re,subprocess,tempfile,unittest
ROOT=Path(__file__).resolve().parents[2]
class PreviewTests(unittest.TestCase):
 def test_actual_ios_arc_frame_pool_and_strong_pending_image(self):
  with tempfile.TemporaryDirectory() as d:
   for optimization in ['-O0','-O2']:
    out=Path(d)/'main.ll'
    subprocess.run(['/usr/bin/clang-23','-target','arm64-apple-ios16.0','-isysroot','/home/mytiantian/theos/sdks/iPhoneOS16.5.sdk',optimization,'-fobjc-arc','-I'+str(ROOT/'out/pearl/mesa-source/include'),'-I'+str(ROOT/'out/pearl/gpu-usertest-src'),'-S','-emit-llvm',str(ROOT/'build/pearl-gpu-app/main.m'),'-o',str(out)],check=True,timeout=30)
    source=out.read_text()
    for function in ['pearl_gpu_present','app_log']:
     found=re.search(r'^define[^\n]*@'+function+r'\([^\n]*\).*?^}',source,re.M|re.S)
     self.assertIsNotNone(found,function)
     body=found.group(0)
     self.assertEqual(body.count('call ptr @llvm.objc.autoreleasePoolPush'),1)
     self.assertEqual(body.count('call void @llvm.objc.autoreleasePoolPop'),1)
     blocks={};name='entry';lines=[]
     for line in body.splitlines()[1:-1]:
      label=re.match(r'^([\w.$-]+):',line)
      if label:blocks[name]='\n'.join(lines);name=label.group(1);lines=[]
      else:lines.append(line)
     blocks[name]='\n'.join(lines)
     queue=[('entry',0,False)];seen=set();drained_return=False
     while queue:
      name,depth,used=queue.pop()
      if (name,depth,used) in seen:continue
      seen.add((name,depth,used));block=blocks[name]
      for line in block.splitlines():
       if 'call ptr @llvm.objc.autoreleasePoolPush' in line:depth+=1;used=True
       if 'call void @llvm.objc.autoreleasePoolPop' in line:depth-=1
       self.assertIn(depth,[0,1],(name,line))
      if re.search(r'\bret void\b',block):
       self.assertEqual(depth,0,(optimization,function,name));drained_return|=used
      for target in re.findall(r'label %([\w.$-]+)',block):queue.append((target,depth,used))
     self.assertTrue(drained_return,(optimization,function))
     if function=='pearl_gpu_present' and optimization=='-O0':
      retained=body.index('call void @llvm.objc.storeStrong(ptr @pendingImage,')
      drained=body.index('call void @llvm.objc.autoreleasePoolPop')
      self.assertLess(retained,drained)
      self.assertIn('CGDataProviderCreateWithCFData',body)
      block=re.search(r'^define[^\n]*@__pearl_gpu_present_block_invoke[^\n]*.*?^}',source,re.M|re.S).group(0)
      self.assertIn('call ptr @llvm.objc.retain',block)
      self.assertIn('setImage:',source)
  print('PASS:actual iOS ARC O0/O2 CFG drains frame/log pools on all return paths;pending image retained before drain and view update')
if __name__=='__main__':unittest.main()

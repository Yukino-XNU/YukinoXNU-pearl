from pathlib import Path
import os,subprocess,tempfile,unittest
from test_pearl_native import function
ROOT=Path(__file__).resolve().parents[2]
class SubmitTests(unittest.TestCase):
 def test_cache_visibility_and_preserved_registers(self):
  source=(ROOT/'application/gpu/pearl_native.cpp').read_text()
  model=(ROOT/'build/tests/pearl_native_submit_test.cpp').read_text()
  model=model.replace('ACTUAL_FLUSH',function(source,'constexpr uint64_t csFlushCaches('))
  body=function(source,'bool groupSubmit(').replace('__asm__ volatile("dsb sy" ::: "memory");','++barriers;')
  model=model.replace('ACTUAL_SUBMIT',body)
  with tempfile.TemporaryDirectory() as directory:
   p=Path(directory);(p/'submit.cpp').write_text(model)
   subprocess.run([os.environ.get('HOST_CXX','c++'),'-std=c++17','-O2','-Wall','-Wextra','-Werror','-fsanitize=address,undefined',str(p/'submit.cpp'),'-o',str(p/'submit')],check=True)
   for flag in ['0','1']:subprocess.run([str(p/'submit'),flag],check=True,timeout=30)
if __name__=='__main__':unittest.main()

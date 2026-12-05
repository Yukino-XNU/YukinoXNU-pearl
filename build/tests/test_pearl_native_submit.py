from pathlib import Path
import os,subprocess,tempfile,unittest
from test_pearl_native import function
ROOT=Path(__file__).resolve().parents[2]
class SubmitTests(unittest.TestCase):
 def test_resource_creation_rejects_invalid_replies_before_allocation(self):
  source=(ROOT/'application/gpu/pearl_native.cpp').read_text()
  model=(ROOT/'build/tests/pearl_native_output_test.cpp').read_text()
  model=model.replace('ACTUAL_MACROS',source[source.index('#define NEED_IN('):source.index('IOReturn MaliClient::submitError(')])
  cases=['MALI_VM_CREATE','MALI_BO_CREATE','MALI_BO_CREATE_HOST','MALI_GROUP_CREATE','MALI_HEAP_CREATE']
  model=model.replace('ACTUAL_CASES','\n'.join(function(source,'case '+case+':') for case in cases))
  with tempfile.TemporaryDirectory() as directory:
   p=Path(directory);(p/'output.cpp').write_text(model)
   subprocess.run([os.environ.get('HOST_CXX','c++'),'-std=c++17','-O2','-Wall','-Wextra','-Werror','-fsanitize=address,undefined','-I'+str(ROOT/'application/include'),str(p/'output.cpp'),'-o',str(p/'output')],check=True)
   r=subprocess.run([str(p/'output')],capture_output=True,text=True,timeout=15)
   self.assertEqual(r.returncode,0,r.stdout+r.stderr)
 def test_actual_dispatch_backpressure_and_terminal_errors(self):
  source=(ROOT/'application/gpu/pearl_native.cpp').read_text()
  model=(ROOT/'build/tests/pearl_native_dispatch_test.cpp').read_text()
  model=model.replace('ACTUAL_FLUSH',function(source,'constexpr uint64_t csFlushCaches('))
  model=model.replace('ACTUAL_SUBMIT',function(source,'bool groupSubmit(').replace('__asm__ volatile("dsb sy" ::: "memory");','++barriers;'))
  model=model.replace('ACTUAL_MACROS',source[source.index('#define NEED_IN('):source.index('IOReturn MaliClient::submitError(')])
  model=model.replace('ACTUAL_ERROR',function(source,'IOReturn MaliClient::submitError('))
  model=model.replace('ACTUAL_CASE',function(source,'case MALI_GROUP_SUBMIT:'))
  model=model.replace('ACTUAL_EXTERNAL',function(source,'IOReturn MaliClient::externalMethod('))
  with tempfile.TemporaryDirectory() as directory:
   p=Path(directory);(p/'dispatch.cpp').write_text(model)
   subprocess.run([os.environ.get('HOST_CXX','c++'),'-std=c++17','-O2','-Wall','-Wextra','-Werror','-fsanitize=address,undefined',str(p/'dispatch.cpp'),'-o',str(p/'dispatch')],check=True)
   for case in range(11):
    r=subprocess.run([str(p/'dispatch'),str(case)],capture_output=True,text=True,timeout=15)
    self.assertEqual(r.returncode,0,r.stdout+r.stderr)
 def test_cache_visibility_and_preserved_registers(self):
  source=(ROOT/'application/gpu/pearl_native.cpp').read_text()
  model=(ROOT/'build/tests/pearl_native_submit_test.cpp').read_text()
  model=model.replace('ACTUAL_FLUSH',function(source,'constexpr uint64_t csFlushCaches('))
  body=function(source,'bool groupSubmit(').replace('__asm__ volatile("dsb sy" ::: "memory");','++barriers;')
  model=model.replace('ACTUAL_SUBMIT',body)
  with tempfile.TemporaryDirectory() as directory:
   p=Path(directory);(p/'submit.cpp').write_text(model)
   subprocess.run([os.environ.get('HOST_CXX','c++'),'-std=c++17','-O2','-Wall','-Wextra','-Werror','-fsanitize=address,undefined',str(p/'submit.cpp'),'-o',str(p/'submit')],check=True)
   for flag in ['0','1','2','3','4']:subprocess.run([str(p/'submit'),flag],check=True,timeout=30)
if __name__=='__main__':unittest.main()

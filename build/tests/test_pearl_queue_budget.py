"""Check the quarantined queue experiment's properties, not UI stability."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


def experimental_source():
    source = ROOT / 'out/pearl/mesa-source/src/panfrost/vulkan/panvk_physical_device.c'
    patch = ROOT / 'build/pearl-mesa/experimental/0006-darwin-resident-queue-budget.patch'
    with tempfile.TemporaryDirectory(prefix='pearl-queue-experiment-') as directory:
        output = Path(directory) / 'panvk.c'
        subprocess.run(['patch', '--batch', '--fuzz=0', '-o', str(output),
                        str(source), str(patch)], check=True, capture_output=True)
        return output.read_text()


class QueueBudgetTests(unittest.TestCase):
    def test_real_properties_preserve_linux_and_limit_darwin_residency(self):
        source = experimental_source()
        start = source.index('const VkQueueFamilyProperties qfamily_props[')
        end = source.index('\n   };', start) + len('\n   };')
        declaration = source[start:end]
        model = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#define PANVK_QUEUE_FAMILY_COUNT 2
#define PANVK_QUEUE_FAMILY_GPU 0
#define PANVK_QUEUE_FAMILY_BIND 1
#define VK_QUEUE_GRAPHICS_BIT 1
#define VK_QUEUE_COMPUTE_BIT 2
#define VK_QUEUE_TRANSFER_BIT 4
#define VK_QUEUE_SPARSE_BINDING_BIT 8
typedef struct {unsigned width,height,depth;} Extent;
typedef struct {unsigned queueFlags,queueCount,timestampValidBits;Extent minImageTransferGranularity;} VkQueueFamilyProperties;
struct {struct {struct {struct {unsigned gpu_can_query_timestamp;} props;} *dev;} kmod;} physical;
static void check(unsigned arch,unsigned timestamps){
 __typeof__(*physical.kmod.dev) dev={0};dev.props.gpu_can_query_timestamp=timestamps;
 physical.kmod.dev=&dev;
 __typeof__(physical) *physical_device=&physical;
DECLARATION
 const VkQueueFamilyProperties *gpu=&qfamily_props[PANVK_QUEUE_FAMILY_GPU];
 assert(gpu->queueFlags==7&&gpu->minImageTransferGranularity.width==1);
 assert(gpu->timestampValidBits==(arch>=10&&timestamps?64:0));
 assert(qfamily_props[PANVK_QUEUE_FAMILY_BIND].queueCount==1);
#ifdef __APPLE__
 assert(gpu->queueCount==1);
 /* Each real VkQueue consumes a pinned CSG. Four independent devices fit;
  * the previous two-queue advertisement left no slot for the third. */
 assert(4/gpu->queueCount==4);
#else
 assert(gpu->queueCount==(arch>=10?2:1));
#endif
}
int main(void){for(unsigned arch=6;arch<=13;arch++)for(unsigned t=0;t<2;t++)check(arch,t);puts("PanVK real queue properties: Darwin resident budget and Linux behavior PASS");}
'''.replace('DECLARATION', declaration)
        with tempfile.TemporaryDirectory(prefix='pearl-queue-budget-') as directory:
            path = Path(directory)
            (path / 'model.c').write_text(model)
            for darwin in (False, True):
                subprocess.run([os.environ.get('HOST_CC', 'cc'), '-std=gnu11', '-Wall', '-Wextra',
                                '-Werror', '-fsanitize=address,undefined',
                                *(['-D__APPLE__'] if darwin else ['-U__APPLE__']),
                                str(path / 'model.c'), '-o', str(path / 'model')], check=True)
                subprocess.run([str(path / 'model')], check=True, timeout=15)


if __name__ == '__main__':
    unittest.main()

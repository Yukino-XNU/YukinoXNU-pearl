#!/usr/bin/env python3
"""Run the native Bluetooth TX queue with fragmented H4 and backpressure."""
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


class BluetoothStreamTests(unittest.TestCase):
    def test_actual_queue_preserves_frames_and_rejects_overflow(self):
        source = (ROOT / "devices/mediatek/xiaomi-pearl/xnu_bluetooth.c").read_text()
        begin = source.index("#define BT_STREAM_BYTES")
        end = source.index("void pearl_bluetooth_request_stop", begin)
        harness = r"""
#include <assert.h>
#include <string.h>
static int bt_tx_lock;
static void lck_mtx_lock(int *p){(void)p;}
static void lck_mtx_unlock(int *p){(void)p;}
static struct {struct {unsigned live;} report;} native;
""" + source[begin:end] + r"""
int main(void){
    unsigned char out[4096];
    const unsigned char reset[]={1,3,12,0},version[]={1,1,16,0};
    assert(pearl_bluetooth_enqueue(reset,4));
    worker_live=1;native.report.live=1;
    assert(!pearl_bluetooth_enqueue(reset,2));
    assert(take_tx(out,sizeof(out))==0);
    assert(!pearl_bluetooth_enqueue(reset+2,2));
    assert(take_tx(out,sizeof(out))==4&&!memcmp(out,reset,4));
    assert(!pearl_bluetooth_enqueue(version,4));
    for(unsigned i=0;i<20000;++i){
        assert(!pearl_bluetooth_enqueue(reset,4));
        assert(take_tx(out,sizeof(out))==4);
    }
    assert(take_tx(out,sizeof(out))==4&&!memcmp(out,reset,4));
    assert(!tx_bytes&&take_tx(out,sizeof(out))==0);
    unsigned char full[BT_STREAM_BYTES];memset(full,0xaa,sizeof(full));
    assert(!pearl_bluetooth_enqueue(full,sizeof(full)));
    assert(pearl_bluetooth_enqueue(reset,4)&&tx_bytes==sizeof(full));
    assert(take_tx(out,sizeof(out))==-1);
    tx_bytes=tx_head=0;
    const unsigned char large[]={2,1,0,0xff,0xff};
    assert(!pearl_bluetooth_enqueue(large,sizeof(large)));
    assert(take_tx(out,sizeof(out))==-1);
    tx_bytes=tx_head=0;stop_requested=1;
    assert(pearl_bluetooth_enqueue(reset,4)&&!tx_bytes);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            (path / "queue.c").write_text(harness)
            subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                            "-Wno-unused-variable", "-fsanitize=address,undefined",
                            str(path / "queue.c"), "-o", str(path / "queue")], check=True)
            subprocess.run([str(path / "queue")], check=True, timeout=5)


if __name__ == "__main__":
    unittest.main()

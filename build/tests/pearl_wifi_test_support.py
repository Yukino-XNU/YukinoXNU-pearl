from pathlib import Path
ROOT=Path(__file__).resolve().parents[2]
def station_test_sources():
    wifi=['station.c','station_wire.c','station_crypto.c','pearl_station.c']
    crypto=['symcipher/aes_ct.c','symcipher/aes_ct_dec.c','symcipher/aes_ct_cbcdec.c','hash/sha1.c','codec/enc32be.c','codec/dec32be.c']
    return [str(ROOT/'application/wifi'/p) for p in wifi]+[str(ROOT/'build/tools/bearssl-source/src'/p) for p in crypto]

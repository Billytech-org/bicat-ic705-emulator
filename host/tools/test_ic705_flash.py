#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Tests of ic705_flash.py on synthetic update files: pseudo-random bytes in the container layout, made by the
tool's own scrambler. No Icom bytes are in this file or needed to run it.

    python3 -m pytest host/tools/test_ic705_flash.py -q      (or: python3 host/tools/test_ic705_flash.py)
"""
import hashlib, os, random, struct, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import ic705_flash as F                                    # noqa: E402

VECTORS = bytes.fromhex('18f09fe518f09fe5')


def body(seed=1):
    """a body with the facts the builder checks (ARM vectors), a main header, 0xFF fill and resources"""
    r = random.Random(seed)
    b = bytearray(b'\xff' * F.DOMAIN_LEN)
    b[0:0x4000] = VECTORS + r.randbytes(0x4000 - 8)
    b[0x10000:0x10008] = struct.pack('<II', 0x1000, 0x2000)
    b[0x10008:0x11008] = r.randbytes(0x1000)
    b[0x262000:0x9C0000] = r.randbytes(0x9C0000 - 0x262000)
    return bytes(b)


def container(clear, version=b'4.52-E00', trailer=b'\x5a' * 4096):
    header = bytearray(F.HEADER_LEN)
    header[4:12] = version
    header[0x38:0x3C] = struct.pack('<I', F.DOMAIN_LEN)
    domain = F.scramble(clear, F.feedback_init(header))
    return bytes(header) + domain + hashlib.md5(domain).digest() + trailer


def test_scramble_round_trip_and_the_feedback_runs_on_the_file_offset():
    clear = bytes(range(256)) * 4
    stored = F.scramble(clear, 0x9B)
    assert stored != clear and F.descramble(stored, 0x9B) == clear
    # 0xFF after 0xFF: stored bytes count down by one per byte, (K - n) mod 256 at file offset n
    s = F.scramble(b'\xff' * 8, 0xFF)
    assert [x for x in s] == [(F.KEY - n) & 0xFF for n in range(F.HEADER_LEN, F.HEADER_LEN + 8)]


def test_no_icom_string_is_in_the_builder():
    """the builder checks generic facts only (length field, digest, ARM vectors): no string copied from a firmware"""
    assert not hasattr(F, 'TAG')


def test_feedback_init_is_the_sum_of_the_version_field():
    h = bytearray(F.HEADER_LEN); h[4:12] = b'4.52-E00'
    assert F.feedback_init(h) == 0x9B
    h[4:12] = b'4.52-J00'
    assert F.feedback_init(h) == 0xA0


def test_open_update_returns_the_body_and_the_version():
    clear = body()
    got = F.open_update(container(clear))
    assert got.body == clear and got.version == '4.52-E00'


def test_open_update_refuses_a_damaged_or_foreign_file():
    good = container(body())
    for bad, why in ((good[:-5000 - F.DIGEST_LEN - 4096], 'short'),
                     (good[:0x38] + b'\0\0\0\0' + good[0x3C:], 'domain length'),
                     (good[:0x1000] + bytes([good[0x1000] ^ 1]) + good[0x1001:], 'digest'),
                     (container(b'\0' * 8 + body()[8:]), 'vectors')):
        try:
            F.open_update(bad)
        except F.Refused as e:
            assert why in str(e), (why, str(e))
        else:
            raise AssertionError(f'accepted a file with a bad {why}')


def test_stock_flash_layout():
    clear = body()
    fl = F.stock_flash(clear)
    assert len(fl) == F.FLASH_LEN == 64 << 20
    assert fl[0:0x600000] == clear[0:0x600000]                     # bootstrap + slot A
    assert fl[0x600000:0xC00000] == b'\xff' * 0x600000              # slot B empty, slot marker (0xBF0000) erased
    assert fl[0xC00000:0xFC0000] == clear[0x600000:]                # resources
    assert fl[0xFC0000:] == b'\xff' * (F.FLASH_LEN - 0xFC0000)


def test_blank_eeprom_and_no_overwrite():
    with tempfile.TemporaryDirectory() as d:
        names = F.blank_eeprom(d)
        assert [os.path.basename(n) for n in names] == [f'ee705_{i}.bin' for i in range(4)]
        assert all(open(n, 'rb').read() == b'\xff' * 0x10000 for n in names)
        open(names[1], 'wb').write(b'\0' * 0x10000)
        try:
            F.blank_eeprom(d)
        except F.Refused as e:
            assert 'ee705_1.bin' in str(e) and '--force' in str(e)
        else:
            raise AssertionError('overwrote a settings EEPROM')
        F.blank_eeprom(d, force=True)
        assert open(names[1], 'rb').read() == b'\xff' * 0x10000


def test_command_line_writes_the_flash_and_the_eeprom():
    with tempfile.TemporaryDirectory() as d:
        dat = os.path.join(d, '705X000.dat'); open(dat, 'wb').write(container(body(2), version=b'4.52-J00'))
        out = os.path.join(d, 'run', 'flash.bin')
        r = subprocess.run([sys.executable, os.path.join(HERE, 'ic705_flash.py'), 'flash', dat, out],
                           capture_output=True, text=True)
        assert r.returncode == 0 and '4.52-J00' in r.stdout, r.stdout + r.stderr
        assert open(out, 'rb').read() == F.stock_flash(body(2))
        r = subprocess.run([sys.executable, os.path.join(HERE, 'ic705_flash.py'), 'eeprom', os.path.join(d, 'run', 'ee')],
                           capture_output=True, text=True)
        assert r.returncode == 0 and len(os.listdir(os.path.join(d, 'run', 'ee'))) == 4
        open(dat, 'r+b').write(b'\0' * 0x40)                      # domain length field gone
        r = subprocess.run([sys.executable, os.path.join(HERE, 'ic705_flash.py'), 'flash', dat, out + '2'],
                           capture_output=True, text=True)
        assert r.returncode == 1 and 'refused' in r.stdout and not os.path.exists(out + '2')


if __name__ == '__main__':
    tests = [v for k, v in sorted(globals().items()) if k.startswith('test_')]
    for t in tests:
        t()
        print('ok', t.__name__)
    print(f'{len(tests)} passed')

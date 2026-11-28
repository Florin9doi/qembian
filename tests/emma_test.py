#!/usr/bin/env python3
"""Unit tests for tools/fw/emma.py on synthetic data (no firmware, no Emma install):
python3 tests/emma_test.py

The blob cipher is checked against the published RC4 vector; that it is the right cipher for these
archives was verified once by hand - 133 of 133 decrypted files came out byte-identical to the same
decrypt done with the archive's own Java class (com.sonyericsson.cs.ma3.common.security.b)."""
import gzip
import os
import struct
import sys
import tempfile
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tools'))
sys.path.insert(0, os.path.join(ROOT, 'tools', 'fw'))
import emma


class Rc4Test(unittest.TestCase):
    def test_published_vector(self):
        """RC4 with key "Key" encrypts "Plaintext" to BB F3 16 E8 D9 40 AF 0A D3 (the classic vector
        every RC4 description carries); pins the implementation against a known answer."""
        self.assertEqual(emma.rc4(b'Key', b'Plaintext').hex(), 'bbf316e8d940af0ad3')

    def test_empty_input(self):
        self.assertEqual(emma.rc4(b'Key', b''), b'')

    def test_long_key_cycles(self):
        """the blob key is 24 bytes, longer than the 256-byte schedule step: no wrapping surprises"""
        key = bytes(range(24))
        data = bytes(range(256)) * 3
        self.assertEqual(emma.rc4(key, emma.rc4(key, data)), data)

    def test_blob_key_is_the_clients_base64(self):
        import base64
        self.assertEqual(emma.BLOB_KEY, base64.b64decode('DoL6FBfnYcNJBjH31Vnz6lKATTaDGe4y'))


class BlobTest(unittest.TestCase):
    def enc(self, plain):
        return emma.rc4(emma.BLOB_KEY, gzip.compress(plain, mtime=0))

    def test_gzip_payload_comes_back(self):
        """a FILE_ blob is RC4 over a gzip stream (the first 10 plain bytes are the zip's own header,
        which is why every blob starts with the same 10 bytes)"""
        plain = b'PK\x03\x04\x14\x00\x00\x00\x08\x00' + b'firmware' * 100
        self.assertEqual(emma.decrypt_blob(self.enc(plain)), plain)

    def test_plain_payload_without_gzip(self):
        self.assertEqual(emma.decrypt_blob(emma.rc4(emma.BLOB_KEY, b'not gzipped at all')), b'not gzipped at all')

    def test_icons_are_not_encrypted(self):
        """ICON_* blobs are plain GIF/PNG: nothing in the blob path may touch them"""
        with tempfile.TemporaryDirectory() as d:
            open(os.path.join(d, 'ICON_100277111_1145972579000'), 'wb').write(b'GIF89a' + bytes(10))
            open(os.path.join(d, 'FILE_1_2_3_4_5_INFILE_LONGTERM'), 'wb').write(b'\xe3\x01')
            blobs, icons = emma.blobmap(d)
            self.assertEqual(list(icons), ['ICON_100277111_1145972579000'])
            self.assertEqual(list(blobs), [('1', '2', '3', '4', '5', 'INFILE_LONGTERM')])


class ScriptTest(unittest.TestCase):
    def test_quotes_numbers_and_null(self):
        self.assertEqual(emma.splits("1,'a',NULL,'it''s'"), [1, 'a', None, "it's"])

    def test_value_with_a_newline_keeps_the_statement_together(self):
        """decrypted descriptions can carry a newline; HSQLDB writes one statement per line, so the
        parser must not split there."""
        text = ("CREATE MEMORY TABLE T(A VARCHAR,B VARCHAR)\n"
                "INSERT INTO T VALUES('first\nsecond','x')\n")
        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, 'script')
            open(p, 'w').write(text)
            rows = emma.parse_script(p)
        self.assertEqual(rows['T'], [{'A': 'first\nsecond', 'B': 'x'}])


class LocalDbTest(unittest.TestCase):
    """the (model, CDA) grouping of the DB's files into firmware sets"""

    def script(self, files, scripts, ids):
        out = ['CREATE MEMORY TABLE TBLFILE(FIL_LOCAL_PK INTEGER,FIL_SERVER_ID VARCHAR,FIL_SERVERVERSION_ID VARCHAR,'
               'FIL_SERVERVERSIONNAME VARCHAR,FIL_NAME VARCHAR,FIL_FORMATNAME VARCHAR,FIL_SECURITYNAME VARCHAR,'
               'FIL_TYPENAME VARCHAR,FIL_SERVERCONTENTINFO_ID VARCHAR,FIL_CONTENTLENGTH VARCHAR,'
               'FIL_BLOB_CHECKSUM VARCHAR,FIL_SERVERFILE_LASTUPDATED VARCHAR,FIL_SERVERVERSION_LASTUPDATED VARCHAR,'
               'FIL_PRESENTATION VARCHAR,FIL_DESCRIPTION VARCHAR,FIL_RELEASENOTES VARCHAR)',
               'CREATE MEMORY TABLE TBLFILETOSCRIPT(FTS_LOCAL_PK INTEGER,FTS_SCR_MAIN_LOCAL_FK INTEGER,'
               'FTS_SCR_SUB_LOCAL_FK INTEGER,FTS_SCRR_ROWNUMBER VARCHAR,FTS_FIL_LOCAL_FK INTEGER,'
               'FTS_FIL_SERVER_ID VARCHAR,FTS_FIL_RELEASESTATUS INTEGER,FTS_SCR_SERVER_ID VARCHAR,'
               'FTS_SCR_DOMAIN_ID VARCHAR)',
               'CREATE MEMORY TABLE TBLIDENTIFIERSTOSCRIPT(ITS_LOCAL_PK INTEGER,ITS_SCR_LOCAL_FK INTEGER,'
               'ITS_IDENTIFIERCATEGORY VARCHAR,ITS_IDENTIFIERVALUE VARCHAR,ITS_CLIENTDESCRIPTION VARCHAR)']
        for i, (pk, name, ver, typ) in enumerate(files):
            out.append("INSERT INTO TBLFILE VALUES(%d,'%d','%d','%s','%s','BIN','INFILE_LONGTERM','%s',"
                       "'%d','100',NULL,'1','2','','','')" % (pk, 1000 + pk, 2000 + pk, ver, name, typ, pk))
        for n, (main, pk) in enumerate(scripts):
            out.append("INSERT INTO TBLFILETOSCRIPT VALUES(%d,%d,0,'1',%d,'x',3,'y','z')" % (n, main, pk))
        for n, (scr, cat, val) in enumerate(ids):
            out.append("INSERT INTO TBLIDENTIFIERSTOSCRIPT VALUES(%d,%d,'%s','%s',NULL)" % (n, scr, cat, val))
        return '\n'.join(out) + '\n'

    def build(self, files, filescripts, ids):
        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, 'ma3localdb.script')
            open(p, 'w').write(self.script(files, filescripts, ids))
            return emma.localdb(p)

    FILES = [
        (1, 'CXC162109_ACPU_EN_CoreOS', 'R6G04', 'ARMSOFTWARE'),
        (2, 'CXC162109_ACPU_EN_ROFS1', 'R6G04', 'ARMSOFTWARE'),
        (3, 'CDA162024/52_ACPU_EN_ROFS2_Trade_Indonesia', 'R8A', 'ARMSOFTWARE'),
        (4, 'CAH162996_GDF_EN_Settings_GenericLock', 'R6F38', 'GDFS'),
        (5, 'only one file', 'R1A', 'ARMSOFTWARE'),
    ]

    def test_two_customisations_of_one_model_share_the_core(self):
        files, sets = self.build(
            self.FILES,
            [(100, 1), (100, 2), (100, 3), (101, 1), (101, 2), (101, 4), (102, 5)],
            [(100, 'Model', 'P1i'), (100, 'CDA', 'CDA162024/52'),
             (101, 'Model', 'P1i'), (101, 'CDA', 'CDA162022/2')])
        self.assertEqual(sorted(sets), ['SE-P1i/R6G04-CDA162022-2', 'SE-P1i/R6G04-CDA162024-52'])
        self.assertEqual(sets['SE-P1i/R6G04-CDA162024-52'], [1, 2, 3])
        self.assertEqual(sets['SE-P1i/R6G04-CDA162022-2'], [1, 2, 4])

    def test_single_cda_file_does_not_join_the_other_customisation(self):
        files, sets = self.build(self.FILES, [(100, 1), (100, 2), (100, 3), (101, 1), (101, 2), (101, 4)],
                                 [(100, 'Model', 'P1i'), (100, 'CDA', 'CDA162024/52'),
                                  (101, 'Model', 'P1i'), (101, 'CDA', 'CDA162022/2')])
        self.assertNotIn(4, sets['SE-P1i/R6G04-CDA162024-52'])
        self.assertNotIn(3, sets['SE-P1i/R6G04-CDA162022-2'])

    def test_a_set_without_a_core_is_not_a_firmware_set(self):
        """\"Set product to P1\" scripts carry one GDFS file: they must not become a ROM set"""
        _, sets = self.build(self.FILES, [(102, 5)], [(102, 'Model', 'P1i')])
        self.assertEqual(sets, {})

    def test_model_aliases_give_one_set_and_the_version_loses_its_R(self):
        """P1c/P1i and G700/G700B are the same firmware under two model codes; the core's version has
        a trailing R in the archive (R6A16R) that the phone's own version.txt does not (R6A16)"""
        files = [(1, 'CXC162074_ACPU_LL_CoreOS', 'R6A16R', 'ARMSOFTWARE'),
                 (2, 'CXC162074_ACPU_LL_ROFS1', 'R6A16R', 'ARMSOFTWARE')]
        _, sets = self.build(files, [(100, 1), (100, 2)],
                             [(100, 'Model', 'P1i'), (100, 'Model', 'P1c')])
        self.assertEqual(list(sets), ['SE-P1c_P1i/R6A16'])

    def test_cda_read_from_the_file_name(self):
        """the CDA of a customer image is in its name even when the script does not say it"""
        files = [(1, 'CXC162109_ACPU_EN_CoreOS', 'R6G04', 'ARMSOFTWARE'),
                 (2, 'CXC162109_ACPU_EN_ROFS1', 'R6G04', 'ARMSOFTWARE'),
                 (3, 'CDA162024/52_ACPU_EN_ROFS2_Trade_Indonesia', 'R8A', 'ARMSOFTWARE')]
        _, sets = self.build(files, [(100, 1), (100, 2), (100, 3)], [(100, 'Model', 'P1i')])
        self.assertEqual(list(sets), ['SE-P1i/R6G04-CDA162024-52'])


class SafeTest(unittest.TestCase):
    def test_names_from_the_db_are_made_path_safe(self):
        self.assertEqual(emma.safe('DobP/vIH+y\\u000a=='), 'DobP_vIH+y')
        self.assertEqual(emma.safe(''), 'file')
        self.assertNotIn('/', emma.safe('a/b/c'))


if __name__ == '__main__':
    unittest.main(verbosity=2)

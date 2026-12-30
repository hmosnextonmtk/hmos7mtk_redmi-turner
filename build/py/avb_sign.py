#!/usr/bin/env python3
"""Generate an AVB RSA-4096 key, build a signed vbmeta (hash descriptor for the
whole system image) and append it to an EROFS image with a proper AVB footer.

Why: K Pad's first-stage init enforces AVB for DSU images even when the device
is unlocked. Our previous footer was unsigned (OK_NOT_SIGNED) and got rejected.
This time we sign the vbmeta with our own key and also drop the matching public
key into the image (/avb/{q,r,s}-gsi.avbpubkey), which is exactly what init
copies to /metadata/gsi/dsu/avb/ for the GSI key chain.

usage:
  avb_sign.py keygen <outdir>                 -> key.pem + avbpubkey blobs
  avb_sign.py sign <data.img> <out.img> <key.pem> <avbpubkey.bin> [align]
"""
import hashlib
import os
import re
import struct
import subprocess
import sys

ALG_SHA256_RSA4096 = 2
FLAG_VERIFICATION_DISABLED = 2
TAG_HASH = 2
TAG_HASHTREE = 1
FLAG_HASHTREE_DISABLED = 1


def sh(*args):
    return subprocess.run(args, capture_output=True, text=True, check=True).stdout


def keygen(outdir):
    os.makedirs(outdir, exist_ok=True)
    pem = os.path.join(outdir, 'key.pem')
    if not os.path.exists(pem):
        sh('openssl', 'genrsa', '-out', pem, '4096')
    txt = sh('openssl', 'rsa', '-in', pem, '-text', '-noout')
    n_hex = re.search(r'modulus:\n((?:\s+[0-9a-f:]+\n)+)', txt).group(1)
    d_hex = re.search(r'privateExponent:\n((?:\s+[0-9a-f:]+\n)+)', txt).group(1)
    n = int(''.join(n_hex.split()).replace(':', ''), 16)
    d = int(''.join(d_hex.split()).replace(':', ''), 16)
    nbits = n.bit_length()
    n0inv = (2 ** 32 - pow(n & 0xFFFFFFFF, -1, 2 ** 32)) & 0xFFFFFFFF
    rr = pow(2, nbits * 2, n)
    blob = (struct.pack('>II', nbits, n0inv)
            + n.to_bytes(nbits // 8, 'big')
            + rr.to_bytes(nbits // 8, 'big'))
    pub = os.path.join(outdir, 'avbpubkey.bin')
    open(pub, 'wb').write(blob)
    print(f'keygen: {nbits} bits, pubkey {len(blob)} bytes -> {pub}')
    return pem, pub, n, d


def load_key(pem_path):
    txt = sh('openssl', 'rsa', '-in', pem_path, '-text', '-noout')
    n = int(''.join(re.search(r'modulus:\n((?:\s+[0-9a-f:]+\n)+)', txt).group(1).split()).replace(':', ''), 16)
    d = int(''.join(re.search(r'privateExponent:\n((?:\s+[0-9a-f:]+\n)+)', txt).group(1).split()).replace(':', ''), 16)
    return n, d


def hash_descriptor(partition, image_size, digest, salt=b''):
    name = partition.encode()
    body = struct.pack('>Q', image_size)          # image_size
    body += b'sha256'.ljust(32, b'\0')            # hash_algorithm[32]
    body += struct.pack('>LLLL', len(name), len(salt), len(digest), 0)  # name/salt/digest length, flags
    body += b'\0' * 60                            # reserved[60]
    body += name + salt + digest
    pad = (8 - (len(body) % 8)) % 8
    body += b'\0' * pad
    return struct.pack('>QQ', TAG_HASH, len(body)) + body


def build_verity_tree(data, salt, block_size=4096, hash_size=32):
    """dm-verity hash tree, laid out top level first (the order dm-verity and
    avbtool use: the root block sits at tree_offset)."""
    per_block = block_size // hash_size
    cur = [data[i * block_size:(i + 1) * block_size]
           for i in range(len(data) // block_size)]
    levels = []
    while True:
        hashes = [hashlib.sha256(salt + b).digest() for b in cur]
        blocks = []
        for i in range(0, len(hashes), per_block):
            chunk = b''.join(hashes[i:i + per_block])
            blocks.append(chunk.ljust(block_size, b'\0'))
        levels.append(blocks)
        if len(blocks) == 1:
            break
        cur = blocks
    root = hashlib.sha256(salt + levels[-1][0]).digest()
    order = os.environ.get('VERITY_ORDER', 'top')
    lv = list(reversed(levels)) if order == 'top' else list(levels)
    tree = b''.join(b''.join(lvl) for lvl in lv)
    return tree, root, levels



def build_verity_tree_stream(data_path, salt, block_size=4096, hash_size=32):
    """Same layout as build_verity_tree but never holds the image in memory."""
    per_block = block_size // hash_size
    hashes0 = []
    size = 0
    with open(data_path, 'rb') as f:
        while True:
            chunk = f.read(block_size * 4096)
            if not chunk:
                break
            size += len(chunk)
            for i in range(0, len(chunk), block_size):
                blk = chunk[i:i + block_size]
                if len(blk) < block_size:
                    blk = blk.ljust(block_size, b'\0')
                hashes0.append(hashlib.sha256(salt + blk).digest())
    levels = []
    blocks = [b''.join(hashes0[i:i + per_block]).ljust(block_size, b'\0')
              for i in range(0, len(hashes0), per_block)]
    levels.append(blocks)
    while len(blocks) > 1:
        hs = []
        for i in range(0, len(blocks), per_block):
            hs.append(b''.join(hashlib.sha256(salt + b).digest() for b in blocks[i:i + per_block]))
        blocks = [h.ljust(block_size, b'\0') for h in hs]
        levels.append(blocks)
    root = hashlib.sha256(salt + levels[-1][0]).digest()
    order = os.environ.get('VERITY_ORDER', 'top')
    lv = list(reversed(levels)) if order == 'top' else list(levels)
    tree = b''.join(b''.join(lvl) for lvl in lv)
    return tree, root, levels, size


def sign_stream(data_path, out_path, pem_path, pub_path, align=4096):
    pubkey = open(pub_path, 'rb').read()
    key_n, key_d = load_key(pem_path)
    salt = b'kpad-hmos7-dsu-verity-salt-0001'[:32]
    tree, root, levels, data_size = build_verity_tree_stream(data_path, salt)
    desc = hashtree_descriptor('system', data_size, root, salt=salt,
                               tree_offset=data_size, tree_size=len(tree),
                               fec_num_roots=0)
    vbmeta, vdigest, vsig = build_vbmeta(desc, pubkey, key_n, key_d, pem_path)
    if len(vbmeta) % 64:
        vbmeta = vbmeta + b'\0' * (64 - len(vbmeta) % 64)
    before_footer = data_size + len(tree) + len(vbmeta)
    pad = (align - ((before_footer + 64) % align)) % align
    total = before_footer + pad + 64
    footer = bytearray(64)
    footer[0:4] = b'AVBf'
    struct.pack_into('>I', footer, 4, 1)
    struct.pack_into('>I', footer, 8, 0)
    struct.pack_into('>Q', footer, 12, data_size + len(tree))
    struct.pack_into('>Q', footer, 20, data_size + len(tree))
    struct.pack_into('>Q', footer, 28, len(vbmeta))
    with open(out_path, 'wb') as out, open(data_path, 'rb') as src:
        while True:
            chunk = src.read(8 << 20)
            if not chunk:
                break
            out.write(chunk)
        out.write(tree)
        out.write(vbmeta)
        out.write(b'\0' * pad)
        out.write(footer)
    print(f'data={data_size} tree={len(tree)} vbmeta={len(vbmeta)} total={total} '
          f'root={root.hex()[:16]}.. sig={vsig[:8].hex()}..')
    em2 = pow(int.from_bytes(vsig, 'big'), 65537, key_n).to_bytes(len(vsig), 'big')
    ok = (em2[0:2] == b'\x00\x01' and em2.endswith(vdigest)
          and b'\x00' in em2[2:len(em2)-len(vdigest)])
    print('signature self-check:', 'OK' if ok else 'FAILED')

def hashtree_descriptor(partition, image_size, root_digest, salt=b'',
                      tree_offset=0, tree_size=0, data_block=4096, hash_block=4096,
                      fec_num_roots=0, fec_offset=0, fec_size=0):
    name = partition.encode()
    body = struct.pack('>L', 1)                    # dm_verity_version
    body += struct.pack('>Q', image_size)          # image_size
    body += struct.pack('>Q', tree_offset)         # tree_offset
    body += struct.pack('>Q', tree_size)           # tree_size
    body += struct.pack('>LLL', data_block, hash_block, fec_num_roots)
    body += struct.pack('>QQ', fec_offset, fec_size)
    body += b'sha256'.ljust(32, b'\0')            # hash_algorithm[32]
    body += struct.pack('>LLL', len(name), len(salt), len(root_digest))
    body += b'\0' * 64                            # reserved[64]
    body += name + salt + root_digest
    body += struct.pack('>L', 0)                   # flags
    pad = (8 - (len(body) % 8)) % 8
    body += b'\0' * pad
    return struct.pack('>QQ', TAG_HASHTREE, len(body)) + body


def build_vbmeta(descriptors, pubkey, key_n, key_d, key_pem_path):
    nbytes = key_n.bit_length() // 8
    auth = bytearray(576)
    aux = bytearray()

    desc = descriptors.ljust((len(descriptors) + 63) // 64 * 64, b'\0')
    aux += desc
    pk_off = len(aux)
    aux += pubkey
    # the whole vbmeta struct must stay 64-byte aligned (avbtool pads it too)
    while (256 + len(auth) + len(aux)) % 64:
        aux += b'\0'
    aux_size = len(aux)

    header = bytearray(256)
    header[0:4] = b'AVB0'
    struct.pack_into('>I', header, 4, 1)                      # required major
    struct.pack_into('>I', header, 8, 0)                      # required minor
    struct.pack_into('>Q', header, 12, len(auth))             # authentication block size
    struct.pack_into('>Q', header, 20, aux_size)              # auxiliary block size
    struct.pack_into('>I', header, 28, ALG_SHA256_RSA4096)    # algorithm
    struct.pack_into('>Q', header, 32, 0)                     # hash_offset
    struct.pack_into('>Q', header, 40, 32)                    # hash_size
    struct.pack_into('>Q', header, 48, 32)                    # signature_offset
    struct.pack_into('>Q', header, 56, nbytes)                # signature_size
    struct.pack_into('>Q', header, 64, pk_off)                # public_key_offset
    struct.pack_into('>Q', header, 72, len(pubkey))           # public_key_size
    struct.pack_into('>Q', header, 80, pk_off + len(pubkey))  # pk metadata offset
    struct.pack_into('>Q', header, 88, 0)                     # pk metadata size
    struct.pack_into('>Q', header, 96, 0)                     # descriptors_offset
    struct.pack_into('>Q', header, 104, len(desc))            # descriptors_size
    struct.pack_into('>Q', header, 112, 0)                    # rollback index
    struct.pack_into('>I', header, 120, FLAG_HASHTREE_DISABLED)  # flags
    struct.pack_into('>I', header, 124, 0)                    # rollback index location
    _rel = b'avbtool 1.4.0'
    header[128:128 + len(_rel)] = _rel   # NOTE: must not change header length

    signed_blob = bytes(header) + bytes(aux)
    digest = hashlib.sha256(signed_blob).digest()
    # Real Android AVB images are signed with the standard PKCS#1 v1.5
    # (DigestInfo included) form -- verified against boot.img's own vbmeta --
    # so let openssl produce exactly that instead of hand-rolling the padding.
    import subprocess, tempfile
    with tempfile.NamedTemporaryFile(delete=False) as tf:
        tf.write(signed_blob)
        blob_path = tf.name
    try:
        sig = subprocess.run(['openssl', 'dgst', '-sha256', '-sign', key_pem_path, blob_path],
                             capture_output=True, check=True).stdout
    finally:
        import os as _os
        _os.unlink(blob_path)
    assert len(sig) == nbytes, (len(sig), nbytes)
    auth[0:32] = digest
    auth[32:32 + nbytes] = sig
    return bytes(header) + bytes(auth) + bytes(aux), digest, sig


def sign(data_path, out_path, pem_path, pub_path, align=4096):
    data = open(data_path, 'rb').read()
    pubkey = open(pub_path, 'rb').read()
    key_n, key_d = load_key(pem_path)
    # fs_mgr insists on a *hashtree* descriptor for /system, and it also builds
    # a real dm-verity table from it, so hand it a genuine hash tree: the tree
    # blocks are appended after the filesystem data and the root digest is
    # computed with the same salt that goes into the descriptor.
    salt = b'kpad-hmos7-dsu-verity-salt-0001'[:32]
    data_size = len(data)
    tree, root, levels = build_verity_tree(data, salt)
    desc = hashtree_descriptor('system', data_size, root, salt=salt,
                               tree_offset=data_size, tree_size=len(tree),
                               fec_num_roots=0)
    data = data + tree
    print(f'verity: tree {len(tree)} bytes, {len(levels)} levels, '
          f'tree_offset={data_size} root={root.hex()[:16]}..')
    vbmeta, vdigest, vsig = build_vbmeta(desc, pubkey, key_n, key_d, pem_path)
    if len(vbmeta) % 64:                       # keep the struct 64-byte aligned
        vbmeta = vbmeta + b'\0' * (64 - len(vbmeta) % 64)

    before_footer = len(data) + len(vbmeta)
    pad = (align - ((before_footer + 64) % align)) % align
    total = before_footer + pad + 64
    footer = bytearray(64)
    footer[0:4] = b'AVBf'
    struct.pack_into('>I', footer, 4, 1)
    struct.pack_into('>I', footer, 8, 0)
    struct.pack_into('>Q', footer, 12, len(data))
    struct.pack_into('>Q', footer, 20, len(data))
    struct.pack_into('>Q', footer, 28, len(vbmeta))
    with open(out_path, 'wb') as f:
        f.write(data)
        f.write(vbmeta)
        f.write(b'\0' * pad)
        f.write(footer)
    print(f'data={len(data)} vbmeta={len(vbmeta)} pad={pad} total={total} '
          f'(%{align}={total % align}) vbmeta_digest={vdigest.hex()[:16]}.. sig={vsig[:8].hex()}..')

    # self-check: public op must reproduce the PKCS#1 padding + vbmeta digest
    em2 = pow(int.from_bytes(vsig, 'big'), 65537, key_n).to_bytes(len(vsig), 'big')
    ok = (em2[0:2] == b'\x00\x01' and em2.endswith(vdigest)
          and b'\x00' in em2[2:len(em2)-len(vdigest)])
    print('signature self-check:', 'OK' if ok else 'FAILED')


if __name__ == '__main__':
    cmd = sys.argv[1]
    if cmd == 'keygen':
        keygen(sys.argv[2])
    elif cmd == 'sign':
        a = sys.argv
        sign(a[2], a[3], a[4], a[5], int(a[6]) if len(a) > 6 else 4096)
    elif cmd == 'sign_stream':
        a = sys.argv
        sign_stream(a[2], a[3], a[4], a[5], int(a[6]) if len(a) > 6 else 4096)
    else:
        sys.exit('usage: keygen <dir> | sign <data> <out> <key.pem> <pubkey.bin> [align]')

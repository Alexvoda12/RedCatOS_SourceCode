#!/usr/bin/env python3
"""Генерация контрольных векторов (KAT) для tls_selftest (RedCatOS)."""
import hashlib, hmac as hmaclib, os, sys
from cryptography.hazmat.primitives.asymmetric import ec, rsa, padding
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric.utils import encode_dss_signature, Prehashed
from cryptography.hazmat.backends import default_backend

def chex(b, name, per=12):
    """C hex-строковый литерал."""
    s = ''.join('\\x%02x' % x for x in b)
    out = 'static const char %s[] =\n' % name
    # нарезаем по per байтам в строки
    parts = [''.join('\\x%02x' % x for x in b[i:i+per]) for i in range(0, len(b), per)]
    for i in range(0, len(parts), 6):
        out += '    "%s"\n' % ''.join(parts[i:i+6])
    return out.rstrip('\n') + ';\n'

def carr(b, name, per=16):
    """C массив байт."""
    out = 'static const uint8_t %s[%d] = {\n' % (name, len(b))
    for i in range(0, len(b), per):
        out += '    ' + ', '.join('0x%02x' % x for x in b[i:i+per]) + ',\n'
    return out.rstrip('\n').rstrip(',') + '\n};\n'

lines = []
def p(s=''): lines.append(s)

# 1. SHA-256("abc")
d = hashlib.sha256(b'abc').digest()
p('/* sha256("abc") */')
p(carr(d, 'kat_sha_abc'))

# 2. HMAC-SHA256 RFC 4231 TC1
out = hmaclib.new(b'\x0b'*20, b'Hi There', hashlib.sha256).digest()
p('/* HMAC-SHA256 RFC4231 TC1: key=0b*20, data="Hi There" */')
p(carr(out, 'kat_hmac_1'))

# 3. AES-128 FIPS-197
try:
    from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
    key = bytes(range(16)); pt = bytes(range(0, 0x100, 0x11))
    c = Cipher(algorithms.AES(key), modes.ECB()).encryptor()
    ct = c.update(pt) + c.finalize()
except Exception:
    ct = None
    sys.stderr.write('AES via cryptography failed\n')
p('/* AES-128 FIPS-197 appendix: key=00..0f, pt=0011..ff */')
p(carr(ct, 'kat_aes_fips'))

# 4. AES-GCM NIST TC4: key=0, iv=0, pt=0 -> ct, tag
from cryptography.hazmat.primitives.ciphers.aead import AESGCM
# AESGCM рандомный nonce — вручную через vectors: используем low-level
from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
def gcm_encrypt(key, iv, pt, aad):
    # через cryptography hazmat AEAD не даёт tag отдельно — используем openssl через ctypes? нет:
    # проще: реализуем через cryptography's AESGCM? он возвращает ct||tag с произвольным nonce — ок!
    a = AESGCM(key)
    return a.encrypt(iv, pt, aad)
cttag = gcm_encrypt(b'\x00'*16, b'\x00'*12, b'\x00'*16, b'')
tc4_ct = cttag[:16]
tc4_tag = cttag[16:]
# известный ответ NIST GCM TC4 (контроль: 0388dace...)
assert tc4_ct.hex() == '0388dace60b6a392f328c2b971b2fe78', tc4_ct.hex()
assert tc4_tag.hex() == 'ab6e47d42cec13bdf53a67b21257bddf', tc4_tag.hex()
p('/* AES-128-GCM NIST TC4: key=0*16, iv=0*12, pt=0*16, aad="" */')
p(carr(tc4_ct, 'kat_gcm_ct'))
p(carr(tc4_tag, 'kat_gcm_tag'))

# 5. bignum: 65^17 mod 3233
assert pow(65, 17, 3233) == 2790
p('/* 65^17 mod 3233 = 2790 (проверка modexp в selftest кодом) */')

# 6. P-256: 2G, 5G
from cryptography.hazmat.primitives.asymmetric.ec import EllipticCurvePublicNumbers
G = ec.EllipticCurvePublicNumbers(0x6b17d1f2e12c4247f8bce6e563a440f277037d812deb33a0f4a13945d898c296,
                                  0x4fe342e2fe1a7f9b8ee7eb4a7c0f9e162bce33576b315ececbb6406837bf51f5,
                                  ec.SECP256R1())
priv2 = ec.derive_private_key(2, ec.SECP256R1())
pub2 = priv2.public_key().public_numbers()
priv5 = ec.derive_private_key(5, ec.SECP256R1())
pub5 = priv5.public_key().public_numbers()
p('/* 2G и 5G (аффинные X||Y) для p256_make_pub(2)/(5) */')
p(carr(pub2.x.to_bytes(32, 'big') + pub2.y.to_bytes(32, 'big'), 'kat_2G'))
p(carr(pub5.x.to_bytes(32, 'big') + pub5.y.to_bytes(32, 'big'), 'kat_5G'))

# 7. ECDSA KAT: фиксированный ключ + подпись
priv_ecdsa = ec.derive_private_key(0x1234567890ABCDEF1234567890ABCDEF1234567890ABCDEF1234567890ABCDEF,
                                   ec.SECP256R1())
pn = priv_ecdsa.public_key().public_numbers()
hash_msg = hashlib.sha256(b'RedCatOS TLS ECDSA test vector').digest()
sig_der = priv_ecdsa.sign(hash_msg, ec.ECDSA(Prehashed(hashes.SHA256())))
# проверка: cryptography принимает raw hash через Prehashed
from cryptography.hazmat.primitives.asymmetric.utils import Prehashed
priv_ecdsa.public_key().verify(sig_der, hash_msg, ec.ECDSA(Prehashed(hashes.SHA256())))
pub_bytes = b'\x04' + pn.x.to_bytes(32, 'big') + pn.y.to_bytes(32, 'big')
p('/* ECDSA KAT: priv=0x1234...cdef (p256), hash=sha256("RedCatOS TLS ECDSA test vector"), sig=DER */')
p(carr(pub_bytes, 'kat_ecdsa_pub'))
p(carr(hash_msg, 'kat_ecdsa_hash'))
p(carr(sig_der, 'kat_ecdsa_sig'))

# 8. ECDH KAT: a и b, общий секрет
a = 0x1111111111111111111111111111111111111111111111111111111111111111
b = 0x2222222222222222222222222222222222222222222222222222222222222222
pa = ec.derive_private_key(a, ec.SECP256R1())
pb = ec.derive_private_key(b, ec.SECP256R1())
ss = pa.exchange(ec.ECDH(), pb.public_key())
p('/* ECDH KAT: privA=11..11, privB=22..22, общий секрет (X, 32 байт) */')
p(carr(ss, 'kat_ecdh_x'))
p(carr(b'\x11'*32, 'kat_ecdh_a'))
p(carr(b'\x22'*32, 'kat_ecdh_b'))
pubB = b'\x04' + pb.public_key().public_numbers().x.to_bytes(32, 'big') + pb.public_key().public_numbers().y.to_bytes(32, 'big')
p(carr(pubB, 'kat_ecdh_pubb'))

# 9. RSA KAT: 2048, PKCS1v15-SHA256
rkey = rsa.generate_private_key(public_exponent=65537, key_size=2048, backend=default_backend())
rn = rkey.public_key().public_numbers()
msg = b'RedCatOS TLS RSA test vector'
rhash = hashlib.sha256(msg).digest()
rsig = rkey.sign(msg, padding.PKCS1v15(), hashes.SHA256())
nbytes = rn.n.to_bytes(256, 'big')
# selftest: rsa_verify_pkcs1_sha256(n, hash, sig)
p('/* RSA KAT: 2048-битный n (сгенерирован openssl-криптографией), e=65537,\n'
  ' * sig = PKCS1v15-SHA256 от "RedCatOS TLS RSA test vector" */')
p(carr(rhash, 'kat_rsa_hash'))
p(carr(nbytes, 'kat_rsa_n'))
p(carr(rsig, 'kat_rsa_sig'))

# 10. X.509: ISRG Root X1 (корневой, не меняется десятилетиями)
cert_path = '/etc/ssl/certs/ISRG_Root_X1.pem'
der = None
if os.path.exists(cert_path):
    pem = open(cert_path, 'rb').read()
    der = serialization.load_pem_public_key if False else None
    from cryptography import x509
    cert = x509.load_pem_x509_certificate(pem, default_backend())
    der = cert.public_bytes(serialization.Encoding.DER)
    print('# x509 cert: subject CN =', cert.subject.get_attributes_for_oid(x509.NameOID.COMMON_NAME)[0].value, file=sys.stderr)
    pub = cert.public_key().public_numbers()
    print('# nlen =', (pub.n.bit_length() + 7) // 8, 'e =', pub.e, file=sys.stderr)
if der:
    p('/* X.509 KAT: ISRG Root X1 (корневой сертификат Let\'s Encrypt,\n'
      ' * срок действия — десятилетия): DER, CN, размер модуля */')
    p(chex(der, 'kat_cert', per=10))

out = '\n'.join(lines)
open('/tmp/opencode/kat_out.txt', 'w').write(out)
print('written', len(out), 'bytes')

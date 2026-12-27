#!/usr/bin/env python3
"""
Sistem CA PEM paketinden BearSSL .rodata trust anchor basligi (ca_anchors.h) uretir.
Yalnizca Python stdlib kullanir.
"""
import base64
import re
import sys
from pathlib import Path

OID_RSA = "1.2.840.113549.1.1.1"
OID_EC  = "1.2.840.10045.2.1"
CURVE_MAP = {
    "1.2.840.10045.3.1.7": "BR_EC_secp256r1",
    "1.3.132.0.34":        "BR_EC_secp384r1",
    "1.3.132.0.35":        "BR_EC_secp521r1",
}


def read_tlv(buf: bytes, off: int):
    if off + 2 > len(buf):
        raise ValueError("TLV EOF")
    tag = buf[off]
    off += 1
    first = buf[off]
    off += 1
    if first < 0x80:
        length = first
    else:
        nbytes = first & 0x7F
        if nbytes == 0 or off + nbytes > len(buf):
            raise ValueError("Gecersiz DER uzunlugu")
        length = int.from_bytes(buf[off:off + nbytes], "big")
        off += nbytes
    end = off + length
    if end > len(buf):
        raise ValueError("TLV tampon sinirini asti")
    return tag, buf[off:end], end


def decode_oid(data: bytes) -> str:
    if not data:
        return ""
    parts = [data[0] // 40, data[0] % 40]
    val = 0
    for b in data[1:]:
        val = (val << 7) | (b & 0x7F)
        if not (b & 0x80):
            parts.append(val)
            val = 0
    return ".".join(str(x) for x in parts)


def parse_cert_ta(der: bytes):
    t, cert, _ = read_tlv(der, 0)
    if t != 0x30:
        return None
    t, tbs, _ = read_tlv(cert, 0)
    if t != 0x30:
        return None

    pos = 0
    t, _, pos = read_tlv(tbs, pos)
    if t == 0xA0:  # [0] EXPLICIT version (v3)
        _, _, pos = read_tlv(tbs, pos)  # serialNumber
    _, _, pos = read_tlv(tbs, pos)      # signature
    _, _, pos = read_tlv(tbs, pos)      # issuer
    _, _, pos = read_tlv(tbs, pos)      # validity

    subj_start = pos
    t, _, pos = read_tlv(tbs, pos)      # subject (tam DER TLV gerekli)
    if t != 0x30:
        return None
    dn_der = tbs[subj_start:pos]

    t, spki, _ = read_tlv(tbs, pos)     # subjectPublicKeyInfo
    if t != 0x30:
        return None

    p2 = 0
    t, alg, p2 = read_tlv(spki, p2)
    if t != 0x30:
        return None
    t, pk_bs, _ = read_tlv(spki, p2)
    if t != 0x03 or len(pk_bs) < 2 or pk_bs[0] != 0x00:
        return None
    pk_bytes = pk_bs[1:]

    p3 = 0
    t, oid_b, p3 = read_tlv(alg, p3)
    if t != 0x06:
        return None
    oid = decode_oid(oid_b)

    if oid == OID_RSA:
        t, rsa_seq, _ = read_tlv(pk_bytes, 0)
        if t != 0x30:
            return None
        pr = 0
        tn, n_raw, pr = read_tlv(rsa_seq, pr)
        te, e_raw, _ = read_tlv(rsa_seq, pr)
        if tn != 0x02 or te != 0x02:
            return None
        n_bytes = n_raw.lstrip(b"\x00") or b"\x00"
        e_bytes = e_raw.lstrip(b"\x00") or b"\x00"
        return ("RSA", dn_der, n_bytes, e_bytes)

    if oid == OID_EC:
        if p3 >= len(alg):
            return None
        tc, curve_b, _ = read_tlv(alg, p3)
        if tc != 0x06:
            return None
        curve = CURVE_MAP.get(decode_oid(curve_b))
        if not curve:
            return None
        return ("EC", dn_der, curve, pk_bytes)

    return None


def main() -> int:
    pem_path = Path(sys.argv[1] if len(sys.argv) > 1 else "/etc/ssl/certs/ca-certificates.crt")
    out_path = Path(sys.argv[2] if len(sys.argv) > 2 else "ca_anchors.h")

    pem_text = pem_path.read_text(encoding="ascii", errors="ignore")
    blocks = re.findall(
        r"-----BEGIN CERTIFICATE-----\s*(.*?)\s*-----END CERTIFICATE-----",
        pem_text, re.DOTALL
    )

    blob = bytearray()
    entries = []
    rsa_count = 0
    ec_count = 0
    skipped = 0

    def push(data: bytes) -> tuple[int, int]:
        off = len(blob)
        blob.extend(data)
        return off, len(data)

    for b64 in blocks:
        der = base64.b64decode("".join(b64.split()))
        parsed = parse_cert_ta(der)
        if not parsed:
            skipped += 1
            continue
        if parsed[0] == "RSA":
            _, dn, n_b, e_b = parsed
            dn_o, dn_l = push(dn)
            n_o, n_l = push(n_b)
            e_o, e_l = push(e_b)
            entries.append(
                f"    {{ {{ (unsigned char *)(TA_BLOB + {dn_o}), {dn_l} }}, BR_X509_TA_CA, "
                f"{{ BR_KEYTYPE_RSA, {{ .rsa = {{ (unsigned char *)(TA_BLOB + {n_o}), {n_l}, "
                f"(unsigned char *)(TA_BLOB + {e_o}), {e_l} }} }} }} }}"
            )
            rsa_count += 1
        else:
            _, dn, curve, q_b = parsed
            dn_o, dn_l = push(dn)
            q_o, q_l = push(q_b)
            entries.append(
                f"    {{ {{ (unsigned char *)(TA_BLOB + {dn_o}), {dn_l} }}, BR_X509_TA_CA, "
                f"{{ BR_KEYTYPE_EC, {{ .ec = {{ {curve}, (unsigned char *)(TA_BLOB + {q_o}), {q_l} }} }} }} }}"
            )
            ec_count += 1

    if not entries:
        print("HATA: Hic CA sertifikasi ayrilamadi.", file=sys.stderr)
        return 1

    lines = [
        "/* Otomatik uretildi: gen_ca_anchors.py - elle duzenlemeyin */",
        "#ifndef KR_CA_ANCHORS_H",
        "#define KR_CA_ANCHORS_H",
        "#include <bearssl.h>",
        "",
        f"static const unsigned char TA_BLOB[{len(blob)}] = {{",
    ]
    for i in range(0, len(blob), 16):
        chunk = ", ".join(f"0x{b:02X}" for b in blob[i:i + 16])
        lines.append(f"    {chunk},")
    lines += [
        "};",
        "",
        f"#define TAs_NUM {len(entries)}u",
        "static const br_x509_trust_anchor TAs[TAs_NUM] = {",
        ",\n".join(entries),
        "};",
        "",
        "#endif /* KR_CA_ANCHORS_H */",
        "",
    ]
    out_path.write_text("\n".join(lines), encoding="ascii")
    print(
        f"Uretildi: {out_path} | Toplam: {len(entries)} (RSA={rsa_count}, EC={ec_count}, "
        f"atlanan={skipped}) | TA_BLOB={len(blob)} B",
        file=sys.stderr,
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

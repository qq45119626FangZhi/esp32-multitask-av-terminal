package com.xiaozhi.display.prov;

import java.math.BigInteger;
import java.security.SecureRandom;

/**
 * 纯 Java 实现的 Curve25519（X25519），仅用于 ESP-IDF protocomm security1
 * （Curve25519 + AES-256-CTR）的密钥协商。
 *
 * 算法与 RFC 7748 一致：标量按小端传入/输出，公钥与共享密钥都是 32 字节小端。
 */
final class X25519 {

    private static final BigInteger P = BigInteger.ONE.shiftLeft(255).subtract(BigInteger.valueOf(19));
    private static final BigInteger A24 = BigInteger.valueOf(121665);
    private static final BigInteger ZERO = BigInteger.ZERO;
    private static final BigInteger ONE = BigInteger.ONE;
    private static final BigInteger BASE_POINT = BigInteger.valueOf(9);

    private static final SecureRandom RANDOM = new SecureRandom();

    private X25519() {
    }

    /** 生成 32 字节私钥（已 clamp） */
    static byte[] generatePrivateKey() {
        byte[] k = new byte[32];
        RANDOM.nextBytes(k);
        clamp(k);
        return k;
    }

    /** 由私钥计算公钥 */
    static byte[] publicKey(byte[] privateKey) {
        return scalarMultiply(privateKey, encodeLittleEndian(BASE_POINT));
    }

    /** 计算共享密钥 */
    static byte[] sharedSecret(byte[] privateKey, byte[] peerPublicKey) {
        if (peerPublicKey == null || peerPublicKey.length != 32) {
            throw new IllegalArgumentException("对端公钥长度必须是 32 字节");
        }
        byte[] u = peerPublicKey.clone();
        // RFC 7748：解码 u 坐标时清掉最高位
        u[31] &= (byte) 0x7F;
        return scalarMultiply(privateKey, u);
    }

    private static void clamp(byte[] k) {
        k[0] &= (byte) 248;
        k[31] &= (byte) 127;
        k[31] |= 64;
    }

    private static byte[] scalarMultiply(byte[] scalar, byte[] uBytes) {
        if (scalar.length != 32) {
            throw new IllegalArgumentException("私钥长度必须是 32 字节");
        }
        // RFC 7748 要求在标量乘法内部做 clamp，保证外部传入的私钥也符合规范
        byte[] k = scalar.clone();
        clamp(k);
        BigInteger x1 = decodeLittleEndian(uBytes);
        BigInteger x2 = ONE;
        BigInteger z2 = ZERO;
        BigInteger x3 = x1;
        BigInteger z3 = ONE;
        int swap = 0;

        for (int t = 254; t >= 0; t--) {
            int bit = (k[t >>> 3] >>> (t & 7)) & 1;
            swap ^= bit;
            if (swap == 1) {
                BigInteger tmp = x2;
                x2 = x3;
                x3 = tmp;
                tmp = z2;
                z2 = z3;
                z3 = tmp;
            }
            swap = bit;

            BigInteger a = x2.add(z2).mod(P);
            BigInteger aa = a.multiply(a).mod(P);
            BigInteger b = x2.subtract(z2).mod(P);
            BigInteger bb = b.multiply(b).mod(P);
            BigInteger e = aa.subtract(bb).mod(P);
            BigInteger c = x3.add(z3).mod(P);
            BigInteger d = x3.subtract(z3).mod(P);
            BigInteger da = d.multiply(a).mod(P);
            BigInteger cb = c.multiply(b).mod(P);

            BigInteger sum = da.add(cb).mod(P);
            BigInteger diff = da.subtract(cb).mod(P);
            x3 = sum.multiply(sum).mod(P);
            z3 = x1.multiply(diff.multiply(diff).mod(P)).mod(P);
            x2 = aa.multiply(bb).mod(P);
            z2 = e.multiply(aa.add(A24.multiply(e)).mod(P)).mod(P);
        }

        if (swap == 1) {
            BigInteger tmp = x2;
            x2 = x3;
            x3 = tmp;
            tmp = z2;
            z2 = z3;
            z3 = tmp;
        }

        BigInteger zInv = z2.modPow(P.subtract(BigInteger.valueOf(2)), P);
        return encodeLittleEndian(x2.multiply(zInv).mod(P));
    }

    private static BigInteger decodeLittleEndian(byte[] bytes) {
        byte[] be = new byte[bytes.length];
        for (int i = 0; i < bytes.length; i++) {
            be[i] = bytes[bytes.length - 1 - i];
        }
        return new BigInteger(1, be);
    }

    private static byte[] encodeLittleEndian(BigInteger value) {
        byte[] be = value.toByteArray();
        byte[] out = new byte[32];
        for (int i = 0; i < 32; i++) {
            int idx = be.length - 1 - i;
            out[i] = idx >= 0 ? be[idx] : 0;
        }
        return out;
    }
}

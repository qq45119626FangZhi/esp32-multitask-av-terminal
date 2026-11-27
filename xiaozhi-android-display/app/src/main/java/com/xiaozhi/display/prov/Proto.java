package com.xiaozhi.display.prov;

import java.io.ByteArrayOutputStream;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;

/**
 * 极简 protobuf 编解码，只覆盖 ESP-IDF protocomm / wifi_provisioning 用到的类型
 * （varint、length-delimited）。不引入 protobuf 运行时依赖，保持包体最小。
 */
final class Proto {

    /** 解析出来的一个字段 */
    static final class Field {
        final int number;
        final int wireType;
        /** wireType == 0 时的值 */
        final long varint;
        /** wireType == 2 时的原始字节 */
        final byte[] data;

        Field(int number, int wireType, long varint, byte[] data) {
            this.number = number;
            this.wireType = wireType;
            this.varint = varint;
            this.data = data;
        }
    }

    private Proto() {
    }

    // ------------------------------------------------------------------
    // 编码
    // ------------------------------------------------------------------

    static final class Writer {
        private final ByteArrayOutputStream out = new ByteArrayOutputStream(64);

        Writer varint(int field, long value) {
            writeTag(field, 0);
            writeVarint(value);
            return this;
        }

        Writer bytes(int field, byte[] value) {
            writeTag(field, 2);
            writeVarint(value.length);
            out.write(value, 0, value.length);
            return this;
        }

        Writer string(int field, String value) {
            return bytes(field, value == null ? new byte[0] : value.getBytes(StandardCharsets.UTF_8));
        }

        byte[] toByteArray() {
            return out.toByteArray();
        }

        private void writeTag(int field, int wireType) {
            writeVarint(((long) field << 3) | wireType);
        }

        private void writeVarint(long value) {
            while ((value & ~0x7FL) != 0) {
                out.write((int) ((value & 0x7F) | 0x80));
                value >>>= 7;
            }
            out.write((int) value);
        }
    }

    // ------------------------------------------------------------------
    // 解码
    // ------------------------------------------------------------------

    static List<Field> parse(byte[] buf) {
        List<Field> fields = new ArrayList<>();
        if (buf == null) {
            return fields;
        }
        int[] pos = {0};
        while (pos[0] < buf.length) {
            long tag = readVarint(buf, pos);
            int number = (int) (tag >>> 3);
            int wire = (int) (tag & 0x07);
            if (number <= 0) {
                throw new IllegalArgumentException("非法 protobuf 字段号");
            }
            switch (wire) {
                case 0: {
                    long v = readVarint(buf, pos);
                    fields.add(new Field(number, 0, v, null));
                    break;
                }
                case 1: {
                    // fixed64：本项目协议里用不到，跳过
                    pos[0] += 8;
                    break;
                }
                case 2: {
                    long len = readVarint(buf, pos);
                    if (len < 0 || pos[0] + len > buf.length) {
                        throw new IllegalArgumentException("protobuf 长度越界");
                    }
                    byte[] data = new byte[(int) len];
                    System.arraycopy(buf, pos[0], data, 0, (int) len);
                    pos[0] += (int) len;
                    fields.add(new Field(number, 2, 0, data));
                    break;
                }
                case 5: {
                    // fixed32：同样用不到
                    pos[0] += 4;
                    break;
                }
                default:
                    throw new IllegalArgumentException("不支持的 protobuf wire type " + wire);
            }
            if (pos[0] > buf.length) {
                throw new IllegalArgumentException("protobuf 数据不完整");
            }
        }
        return fields;
    }

    static Field find(List<Field> fields, int number) {
        for (Field f : fields) {
            if (f.number == number) {
                return f;
            }
        }
        return null;
    }

    static List<Field> findAll(List<Field> fields, int number) {
        List<Field> out = new ArrayList<>();
        for (Field f : fields) {
            if (f.number == number) {
                out.add(f);
            }
        }
        return out;
    }

    /** 取 varint 字段，缺省为 0（proto3 默认值） */
    static long longValue(List<Field> fields, int number) {
        Field f = find(fields, number);
        return f == null ? 0L : f.varint;
    }

    static int intValue(List<Field> fields, int number) {
        return (int) longValue(fields, number);
    }

    /** 取 length-delimited 字段，缺省为空数组 */
    static byte[] bytesValue(List<Field> fields, int number) {
        Field f = find(fields, number);
        return f == null || f.data == null ? new byte[0] : f.data;
    }

    static String stringValue(List<Field> fields, int number) {
        return new String(bytesValue(fields, number), StandardCharsets.UTF_8);
    }

    static List<Field> message(List<Field> fields, int number) {
        Field f = find(fields, number);
        return f == null ? new ArrayList<>() : parse(f.data);
    }

    private static long readVarint(byte[] buf, int[] pos) {
        long result = 0;
        int shift = 0;
        while (true) {
            if (pos[0] >= buf.length || shift > 63) {
                throw new IllegalArgumentException("protobuf varint 解析失败");
            }
            int b = buf[pos[0]++] & 0xFF;
            result |= (long) (b & 0x7F) << shift;
            if ((b & 0x80) == 0) {
                return result;
            }
            shift += 7;
        }
    }
}

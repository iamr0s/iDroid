// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.util.Base64;
import android.util.Xml;

import org.xmlpull.v1.XmlPullParser;
import org.xmlpull.v1.XmlPullParserException;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.text.SimpleDateFormat;
import java.util.ArrayList;
import java.util.IdentityHashMap;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.TimeZone;

/**
 * Minimal lossless Apple binary property list (bplist00) reader and writer used by GuestFiles
 * and HostBluetooth to inspect or update iOS binary plists in-place on device.
 */
final class BPlist {
    static final class UID {
        final long value;
        UID(long value) { this.value = value; }
    }

    static final class DateVal {
        final double appleEpochSeconds;
        DateVal(double s) { this.appleEpochSeconds = s; }
    }

    private BPlist() { }

    static boolean isBinaryPlist(byte[] data) {
        if (data == null || data.length < 40) return false;
        return data[0] == 'b' && data[1] == 'p' && data[2] == 'l' && data[3] == 'i'
                && data[4] == 's' && data[5] == 't' && data[6] == '0' && data[7] == '0';
    }

    static Object parseAny(byte[] data) throws IOException {
        if (data == null || data.length == 0) throw new IOException("empty plist");
        if (isBinaryPlist(data)) return parse(data);
        try {
            XmlPullParser xp = Xml.newPullParser();
            xp.setInput(new ByteArrayInputStream(data), "UTF-8");
            int ev = xp.getEventType();
            while (ev != XmlPullParser.END_DOCUMENT) {
                if (ev == XmlPullParser.START_TAG && !"plist".equals(xp.getName())) {
                    return parseXmlElement(xp);
                }
                ev = xp.next();
            }
            throw new IOException("empty XML plist");
        } catch (XmlPullParserException e) {
            throw new IOException("invalid XML plist", e);
        }
    }

    private static Object parseXmlElement(XmlPullParser xp) throws IOException, XmlPullParserException {
        String tag = xp.getName();
        if ("dict".equals(tag)) {
            Map<String, Object> map = new LinkedHashMap<>();
            String curKey = null;
            int ev = xp.next();
            while (!(ev == XmlPullParser.END_TAG && "dict".equals(xp.getName()))) {
                if (ev == XmlPullParser.END_DOCUMENT) throw new IOException("unclosed <dict>");
                if (ev == XmlPullParser.START_TAG) {
                    if ("key".equals(xp.getName())) {
                        curKey = xp.nextText();
                    } else {
                        Object val = parseXmlElement(xp);
                        if (curKey != null) {
                            map.put(curKey, val);
                            curKey = null;
                        }
                    }
                }
                ev = xp.next();
            }
            return map;
        }
        if ("array".equals(tag)) {
            List<Object> list = new ArrayList<>();
            int ev = xp.next();
            while (!(ev == XmlPullParser.END_TAG && "array".equals(xp.getName()))) {
                if (ev == XmlPullParser.END_DOCUMENT) throw new IOException("unclosed <array>");
                if (ev == XmlPullParser.START_TAG) {
                    list.add(parseXmlElement(xp));
                }
                ev = xp.next();
            }
            return list;
        }
        if ("string".equals(tag)) return xp.nextText();
        if ("integer".equals(tag)) {
            String t = xp.nextText().trim();
            return t.startsWith("0x") || t.startsWith("0X") ? Long.parseUnsignedLong(t.substring(2), 16) : Long.parseLong(t);
        }
        if ("real".equals(tag)) return Double.parseDouble(xp.nextText().trim());
        if ("true".equals(tag)) { xp.nextText(); return Boolean.TRUE; }
        if ("false".equals(tag)) { xp.nextText(); return Boolean.FALSE; }
        if ("data".equals(tag)) return Base64.decode(xp.nextText().trim(), Base64.DEFAULT);
        if ("date".equals(tag)) {
            String ds = xp.nextText().trim();
            try {
                SimpleDateFormat sdf = new SimpleDateFormat("yyyy-MM-dd'T'HH:mm:ss'Z'", Locale.US);
                sdf.setTimeZone(TimeZone.getTimeZone("UTC"));
                long ms = sdf.parse(ds).getTime();
                return new DateVal((ms / 1000.0) - 978307200.0);
            } catch (Exception e) {
                return new DateVal(0.0);
            }
        }
        xp.nextText();
        return null;
    }

    static Object parse(byte[] data) throws IOException {
        if (!isBinaryPlist(data)) throw new IOException("not a bplist00 file");
        int trailerOff = data.length - 32;
        int offsetSize = data[trailerOff + 6] & 0xFF;
        int refSize = data[trailerOff + 7] & 0xFF;
        long numObjects = readBE(data, trailerOff + 8, 8);
        long topObject = readBE(data, trailerOff + 16, 8);
        long offsetTableStart = readBE(data, trailerOff + 24, 8);
        if (numObjects < 1 || numObjects > 2_000_000 || offsetSize < 1 || offsetSize > 8 || refSize < 1 || refSize > 8) {
            throw new IOException("invalid bplist00 trailer");
        }
        int count = (int) numObjects;
        int[] offsets = new int[count];
        int tbl = (int) offsetTableStart;
        for (int i = 0; i < count; i++) {
            offsets[i] = (int) readBE(data, tbl + i * offsetSize, offsetSize);
        }
        Object[] cache = new Object[count];
        boolean[] visiting = new boolean[count];
        return parseObject(data, offsets, refSize, (int) topObject, cache, visiting);
    }

    private static Object parseObject(byte[] d, int[] offsets, int refSize, int idx, Object[] cache, boolean[] visiting)
            throws IOException {
        if (idx < 0 || idx >= offsets.length) throw new IOException("bplist ref out of range: " + idx);
        if (cache[idx] != null) return cache[idx];
        if (visiting[idx]) throw new IOException("cyclic bplist ref: " + idx);
        visiting[idx] = true;
        int pos = offsets[idx];
        int marker = d[pos] & 0xFF;
        int hi = (marker >> 4) & 0x0F;
        int lo = marker & 0x0F;
        Object res;
        switch (hi) {
            case 0x0:
                if (lo == 0x0) res = null;
                else if (lo == 0x8) res = Boolean.FALSE;
                else if (lo == 0x9) res = Boolean.TRUE;
                else throw new IOException("unsupported singleton marker: " + marker);
                break;
            case 0x1: {
                int byteCount = 1 << lo;
                res = readBE(d, pos + 1, byteCount);
                break;
            }
            case 0x2: {
                int byteCount = 1 << lo;
                long bits = readBE(d, pos + 1, byteCount);
                if (byteCount == 4) res = (double) Float.intBitsToFloat((int) bits);
                else if (byteCount == 8) res = Double.longBitsToDouble(bits);
                else throw new IOException("unsupported real width: " + byteCount);
                break;
            }
            case 0x3: {
                long bits = readBE(d, pos + 1, 8);
                res = new DateVal(Double.longBitsToDouble(bits));
                break;
            }
            case 0x4: {
                int[] lenAndPos = readLength(d, pos, lo);
                byte[] bytes = new byte[lenAndPos[0]];
                System.arraycopy(d, lenAndPos[1], bytes, 0, lenAndPos[0]);
                res = bytes;
                break;
            }
            case 0x5: {
                int[] lenAndPos = readLength(d, pos, lo);
                res = new String(d, lenAndPos[1], lenAndPos[0], StandardCharsets.ISO_8859_1);
                break;
            }
            case 0x6: {
                int[] lenAndPos = readLength(d, pos, lo);
                res = new String(d, lenAndPos[1], lenAndPos[0] * 2, StandardCharsets.UTF_16BE);
                break;
            }
            case 0x8: {
                int byteCount = lo + 1;
                res = new UID(readBE(d, pos + 1, byteCount));
                break;
            }
            case 0xA:
            case 0xC: {
                int[] lenAndPos = readLength(d, pos, lo);
                int n = lenAndPos[0];
                int p = lenAndPos[1];
                List<Object> list = new ArrayList<>(n);
                for (int i = 0; i < n; i++) {
                    int ref = (int) readBE(d, p + i * refSize, refSize);
                    list.add(parseObject(d, offsets, refSize, ref, cache, visiting));
                }
                res = list;
                break;
            }
            case 0xD: {
                int[] lenAndPos = readLength(d, pos, lo);
                int n = lenAndPos[0];
                int kPos = lenAndPos[1];
                int vPos = kPos + n * refSize;
                Map<String, Object> map = new LinkedHashMap<>(n);
                for (int i = 0; i < n; i++) {
                    int kRef = (int) readBE(d, kPos + i * refSize, refSize);
                    int vRef = (int) readBE(d, vPos + i * refSize, refSize);
                    Object kObj = parseObject(d, offsets, refSize, kRef, cache, visiting);
                    Object vObj = parseObject(d, offsets, refSize, vRef, cache, visiting);
                    map.put(String.valueOf(kObj), vObj);
                }
                res = map;
                break;
            }
            default:
                throw new IOException("unsupported bplist marker: 0x" + Integer.toHexString(marker));
        }
        visiting[idx] = false;
        if (res != null) cache[idx] = res;
        return res;
    }

    private static int[] readLength(byte[] d, int pos, int lo) throws IOException {
        if (lo != 0x0F) return new int[]{lo, pos + 1};
        int intMarker = d[pos + 1] & 0xFF;
        if (((intMarker >> 4) & 0x0F) != 0x1) throw new IOException("invalid length int marker");
        int byteCount = 1 << (intMarker & 0x0F);
        int len = (int) readBE(d, pos + 2, byteCount);
        return new int[]{len, pos + 2 + byteCount};
    }

    private static long readBE(byte[] d, int pos, int len) {
        long v = 0;
        for (int i = 0; i < len; i++) v = (v << 8) | (d[pos + i] & 0xFFL);
        return v;
    }

    static byte[] write(Object root) throws IOException {
        List<Object> objects = new ArrayList<>();
        Map<String, Integer> stringPool = new LinkedHashMap<>();
        Map<Long, Integer> intPool = new LinkedHashMap<>();
        Integer[] boolPool = new Integer[3];
        IdentityHashMap<Object, Integer> containerIds = new IdentityHashMap<>();

        int rootIdx = flatten(root, objects, stringPool, intPool, boolPool, containerIds);
        int count = objects.size();
        int refSize = minBytes(count - 1);

        ByteArrayOutputStream out = new ByteArrayOutputStream(Math.max(4096, count * 16));
        out.write("bplist00".getBytes(StandardCharsets.US_ASCII));

        int[] offsets = new int[count];
        for (int i = 0; i < count; i++) {
            offsets[i] = out.size();
            Object o = objects.get(i);
            if (o == null) {
                out.write(0x00);
            } else if (o instanceof Boolean) {
                out.write(((Boolean) o) ? 0x09 : 0x08);
            } else if (o instanceof Number && !(o instanceof Double) && !(o instanceof Float)) {
                writeIntObj(out, ((Number) o).longValue());
            } else if (o instanceof Double || o instanceof Float) {
                out.write(0x23);
                writeBE(out, Double.doubleToRawLongBits(((Number) o).doubleValue()), 8);
            } else if (o instanceof DateVal) {
                out.write(0x33);
                writeBE(out, Double.doubleToRawLongBits(((DateVal) o).appleEpochSeconds), 8);
            } else if (o instanceof UID) {
                long v = ((UID) o).value;
                int bc = minBytes(v);
                out.write(0x80 | (bc - 1));
                writeBE(out, v, bc);
            } else if (o instanceof byte[]) {
                byte[] b = (byte[]) o;
                writeHeader(out, 0x4, b.length);
                out.write(b);
            } else if (o instanceof String) {
                String s = (String) o;
                if (isAscii(s)) {
                    byte[] b = s.getBytes(StandardCharsets.US_ASCII);
                    writeHeader(out, 0x5, b.length);
                    out.write(b);
                } else {
                    byte[] b = s.getBytes(StandardCharsets.UTF_16BE);
                    writeHeader(out, 0x6, s.length());
                    out.write(b);
                }
            } else if (o instanceof int[]) {
                int[] refs = (int[]) o;
                if (refs[0] == 0) {
                    int n = refs.length - 1;
                    writeHeader(out, 0xA, n);
                    for (int j = 1; j < refs.length; j++) writeBE(out, refs[j], refSize);
                } else {
                    int n = (refs.length - 1) / 2;
                    writeHeader(out, 0xD, n);
                    for (int j = 1; j < refs.length; j++) writeBE(out, refs[j], refSize);
                }
            } else {
                throw new IOException("unsupported object in bplist serialize: " + o.getClass());
            }
        }

        int offsetTableStart = out.size();
        int offsetSize = minBytes(offsetTableStart);
        for (int i = 0; i < count; i++) {
            writeBE(out, offsets[i], offsetSize);
        }
        for (int i = 0; i < 6; i++) out.write(0);
        out.write(offsetSize);
        out.write(refSize);
        writeBE(out, count, 8);
        writeBE(out, rootIdx, 8);
        writeBE(out, offsetTableStart, 8);
        return out.toByteArray();
    }

    @SuppressWarnings("unchecked")
    private static int flatten(Object o, List<Object> objects, Map<String, Integer> stringPool,
                               Map<Long, Integer> intPool, Integer[] boolPool,
                               IdentityHashMap<Object, Integer> containerIds) {
        if (o == null) {
            if (boolPool[0] == null) { boolPool[0] = objects.size(); objects.add(null); }
            return boolPool[0];
        }
        if (o instanceof Boolean) {
            int slot = ((Boolean) o) ? 2 : 1;
            if (boolPool[slot] == null) { boolPool[slot] = objects.size(); objects.add(o); }
            return boolPool[slot];
        }
        if (o instanceof String) {
            String s = (String) o;
            Integer idx = stringPool.get(s);
            if (idx != null) return idx;
            int id = objects.size();
            objects.add(s);
            stringPool.put(s, id);
            return id;
        }
        if (o instanceof Integer || o instanceof Long || o instanceof Short || o instanceof Byte) {
            long v = ((Number) o).longValue();
            Integer idx = intPool.get(v);
            if (idx != null) return idx;
            int id = objects.size();
            objects.add(v);
            intPool.put(v, id);
            return id;
        }
        if (o instanceof List) {
            Integer existing = containerIds.get(o);
            if (existing != null) return existing;
            List<Object> list = (List<Object>) o;
            int id = objects.size();
            objects.add(null);
            containerIds.put(o, id);
            int[] refs = new int[1 + list.size()];
            refs[0] = 0;
            for (int i = 0; i < list.size(); i++) {
                refs[1 + i] = flatten(list.get(i), objects, stringPool, intPool, boolPool, containerIds);
            }
            objects.set(id, refs);
            return id;
        }
        if (o instanceof Map) {
            Integer existing = containerIds.get(o);
            if (existing != null) return existing;
            Map<String, Object> map = (Map<String, Object>) o;
            int id = objects.size();
            objects.add(null);
            containerIds.put(o, id);
            int n = map.size();
            int[] refs = new int[1 + n * 2];
            refs[0] = 1;
            int i = 0;
            for (Map.Entry<String, Object> e : map.entrySet()) {
                refs[1 + i] = flatten(e.getKey(), objects, stringPool, intPool, boolPool, containerIds);
                refs[1 + n + i] = flatten(e.getValue(), objects, stringPool, intPool, boolPool, containerIds);
                i++;
            }
            objects.set(id, refs);
            return id;
        }
        int id = objects.size();
        objects.add(o);
        return id;
    }

    private static boolean isAscii(String s) {
        for (int i = 0; i < s.length(); i++) {
            char c = s.charAt(i);
            if (c == 0 || c > 0x7F) return false;
        }
        return true;
    }

    private static void writeHeader(ByteArrayOutputStream out, int hiNibble, int len) {
        if (len < 15) {
            out.write((hiNibble << 4) | len);
        } else {
            out.write((hiNibble << 4) | 0x0F);
            writeIntObj(out, len);
        }
    }

    private static void writeIntObj(ByteArrayOutputStream out, long v) {
        if (v < 0) {
            out.write(0x13);
            writeBE(out, v, 8);
        } else if (v <= 0xFFL) {
            out.write(0x10);
            out.write((int) v);
        } else if (v <= 0xFFFFL) {
            out.write(0x11);
            writeBE(out, v, 2);
        } else if (v <= 0xFFFFFFFFL) {
            out.write(0x12);
            writeBE(out, v, 4);
        } else {
            out.write(0x13);
            writeBE(out, v, 8);
        }
    }

    private static int minBytes(long v) {
        if (v < 0) return 8;
        if (v <= 0xFFL) return 1;
        if (v <= 0xFFFFL) return 2;
        if (v <= 0xFFFFFFFFL) return 4;
        return 8;
    }

    private static void writeBE(ByteArrayOutputStream out, long v, int bytes) {
        for (int i = bytes - 1; i >= 0; i--) {
            out.write((int) ((v >>> (i * 8)) & 0xFF));
        }
    }
}

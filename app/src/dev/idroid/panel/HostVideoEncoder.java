// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.graphics.ImageFormat;
import android.media.Image;
import android.media.MediaCodec;
import android.media.MediaCodecInfo;
import android.media.MediaFormat;
import android.os.Build;
import android.os.Bundle;
import android.util.Log;

import java.io.BufferedOutputStream;
import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.EOFException;
import java.io.IOException;
import java.net.InetAddress;
import java.net.ServerSocket;
import java.net.Socket;
import java.nio.ByteBuffer;
import java.util.ArrayList;
import java.util.List;

/**
 * Local loopback Android hardware H.264 (video/avc) MediaCodec offload service on 127.0.0.1:27049
 * for guest airplayd (idroid-vt.dylib). Encodes CarPlay wireless display NV12 ('420f') frames on
 * the host SoC's hardware encoder with zero B-frame latency and returns AVCC NAL payloads + SPS/PPS.
 */
final class HostVideoEncoder {
    private static final String TAG = "iDroid";
    static final int PORT = 27049;
    private static final int MAGIC_VTH1 = 0x56544831; // '1HTV' in little-endian / big-endian wire check
    private static final int CMD_ENCODE = 1;
    private static final int CMD_CLOSE = 2;

    private static HostVideoEncoder instance;

    static synchronized HostVideoEncoder getInstance() {
        if (instance == null) {
            instance = new HostVideoEncoder();
        }
        return instance;
    }

    private volatile boolean running;
    private ServerSocket server;
    private Thread acceptThread;

    private HostVideoEncoder() {
    }

    synchronized void start() {
        if (running) return;
        running = true;
        acceptThread = new Thread(this::acceptLoop, "idroid-host-venc");
        acceptThread.setDaemon(true);
        acceptThread.start();
    }

    synchronized void stop() {
        running = false;
        if (server != null) {
            try {
                server.close();
            } catch (IOException ignored) {
            }
            server = null;
        }
    }

    private void acceptLoop() {
        try (ServerSocket ss = new ServerSocket(PORT, 8, InetAddress.getByName("127.0.0.1"))) {
            ss.setReuseAddress(true);
            server = ss;
            Log.i(TAG, "HostVideoEncoder listening on 127.0.0.1:" + PORT);
            while (running) {
                Socket client = ss.accept();
                client.setTcpNoDelay(true);
                client.setSendBufferSize(512 * 1024);
                client.setReceiveBufferSize(2 * 1024 * 1024);
                Thread worker = new Thread(() -> handleSession(client), "idroid-venc-sess");
                worker.setDaemon(true);
                worker.start();
            }
        } catch (IOException e) {
            if (running) {
                Log.w(TAG, "HostVideoEncoder accept loop stopped", e);
            }
        }
    }

    private static int readLe32(DataInputStream in) throws IOException {
        int b0 = in.readUnsignedByte();
        int b1 = in.readUnsignedByte();
        int b2 = in.readUnsignedByte();
        int b3 = in.readUnsignedByte();
        return b0 | (b1 << 8) | (b2 << 16) | (b3 << 24);
    }

    private static long readLe64(DataInputStream in) throws IOException {
        long lo = readLe32(in) & 0xFFFFFFFFL;
        long hi = readLe32(in) & 0xFFFFFFFFL;
        return lo | (hi << 32);
    }

    private static void writeLe32(DataOutputStream out, int v) throws IOException {
        out.write(v & 0xFF);
        out.write((v >>> 8) & 0xFF);
        out.write((v >>> 16) & 0xFF);
        out.write((v >>> 24) & 0xFF);
    }

    private static void writeLe16(DataOutputStream out, int v) throws IOException {
        out.write(v & 0xFF);
        out.write((v >>> 8) & 0xFF);
    }

    private static MediaCodec createConfiguredAvcEncoder(int width, int height, int fps, int bitrate) throws IOException {
        IOException lastErr = null;
        for (int attempt = 0; attempt < 3; attempt++) {
            MediaCodec codec = null;
            try {
                codec = MediaCodec.createEncoderByType(MediaFormat.MIMETYPE_VIDEO_AVC);
                MediaFormat fmt = MediaFormat.createVideoFormat(MediaFormat.MIMETYPE_VIDEO_AVC, width, height);
                fmt.setInteger(MediaFormat.KEY_COLOR_FORMAT,
                        MediaCodecInfo.CodecCapabilities.COLOR_FormatYUV420Flexible);
                fmt.setInteger(MediaFormat.KEY_BIT_RATE, bitrate);
                fmt.setInteger(MediaFormat.KEY_FRAME_RATE, fps);
                fmt.setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 30);
                if (Build.VERSION.SDK_INT >= 24) {
                    fmt.setInteger(MediaFormat.KEY_COLOR_STANDARD, MediaFormat.COLOR_STANDARD_BT709);
                    fmt.setInteger(MediaFormat.KEY_COLOR_RANGE, MediaFormat.COLOR_RANGE_LIMITED);
                    fmt.setInteger(MediaFormat.KEY_COLOR_TRANSFER, MediaFormat.COLOR_TRANSFER_SDR_VIDEO);
                }
                if (attempt < 2) {
                    int profile = (attempt == 0)
                            ? MediaCodecInfo.CodecProfileLevel.AVCProfileHigh
                            : MediaCodecInfo.CodecProfileLevel.AVCProfileMain;
                    fmt.setInteger(MediaFormat.KEY_PROFILE, profile);
                    int level;
                    if ((long) width * height * fps > 1920L * 1088L * 60L) {
                        level = MediaCodecInfo.CodecProfileLevel.AVCLevel52;
                    } else if (width * height > 1920 * 1088) {
                        level = MediaCodecInfo.CodecProfileLevel.AVCLevel51;
                    } else {
                        level = MediaCodecInfo.CodecProfileLevel.AVCLevel41;
                    }
                    fmt.setInteger(MediaFormat.KEY_LEVEL, level);
                    if (Build.VERSION.SDK_INT >= 29) {
                        fmt.setInteger(MediaFormat.KEY_MAX_B_FRAMES, 0);
                    }
                    fmt.setInteger(MediaFormat.KEY_PRIORITY, 0);
                    if (Build.VERSION.SDK_INT >= 26) {
                        fmt.setInteger(MediaFormat.KEY_LATENCY, 0);
                    }
                }
                codec.configure(fmt, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
                codec.start();
                return codec;
            } catch (Throwable t) {
                if (codec != null) {
                    try {
                        codec.release();
                    } catch (Throwable ignored) {
                    }
                }
                lastErr = (t instanceof IOException) ? (IOException) t : new IOException(t);
            }
        }
        throw lastErr != null ? lastErr : new IOException("avc_encoder_init_failed");
    }

    private void handleSession(Socket sock) {
        MediaCodec codec = null;
        try (Socket s = sock;
             DataInputStream in = new DataInputStream(s.getInputStream());
             DataOutputStream out = new DataOutputStream(new BufferedOutputStream(s.getOutputStream(), 256 * 1024))) {

            int magic = readLe32(in);
            int rawW = readLe32(in);
            int rawH = readLe32(in);
            int fps = readLe32(in);
            int bitrate = readLe32(in);

            int width = rawW & ~1;
            int height = rawH & ~1;
            if (magic != MAGIC_VTH1 || width < 64 || height < 64 || width > 4096 || height > 4096) {
                writeLe32(out, -1);
                out.flush();
                return;
            }
            if (fps <= 0 || fps > 120) fps = 60;
            int defaultBitrate = Math.max(6_000_000, width * height * 5);
            if (bitrate < 500_000 || bitrate > 80_000_000) bitrate = defaultBitrate;

            try {
                codec = createConfiguredAvcEncoder(width, height, fps, bitrate);
            } catch (Throwable t) {
                Log.w(TAG, "HostVideoEncoder failed to configure " + width + "x" + height, t);
                writeLe32(out, -2);
                out.flush();
                return;
            }

            Log.i(TAG, "HostVideoEncoder session opened: " + width + "x" + height
                    + "@" + fps + "fps bitrate=" + bitrate + " codec=" + codec.getName());
            writeLe32(out, 0);
            out.flush();

            int ySize = width * height;
            int uvSize = (width * height) / 2;
            int frameBytes = ySize + uvSize;
            byte[] frameBuf = new byte[frameBytes];
            byte[] cachedSps = null;
            byte[] cachedPps = null;
            int curBitrate = bitrate;
            long frameCount = 0;
            MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();

            while (running) {
                int cmd;
                try {
                    cmd = readLe32(in);
                } catch (EOFException eof) {
                    break;
                }
                if (cmd == CMD_CLOSE) {
                    break;
                }
                if (cmd != CMD_ENCODE) {
                    writeLe32(out, -3);
                    out.flush();
                    break;
                }
                int flags = readLe32(in);
                int reqBitrate = readLe32(in);
                int pixFmt = readLe32(in);
                long ptsUs = readLe64(in);
                in.readFully(frameBuf, 0, frameBytes);

                if (pixFmt != 1) {
                    writeLe32(out, -4);
                    writeLe32(out, 0);
                    writeLe16(out, 0);
                    writeLe16(out, 0);
                    writeLe32(out, 0);
                    out.flush();
                    continue;
                }

                if ((flags & 2) != 0 && reqBitrate >= 500_000 && reqBitrate <= 80_000_000 && reqBitrate != curBitrate) {
                    curBitrate = reqBitrate;
                    Bundle b = new Bundle();
                    b.putInt(MediaCodec.PARAMETER_KEY_VIDEO_BITRATE, curBitrate);
                    try {
                        codec.setParameters(b);
                    } catch (Throwable ignored) {
                    }
                }
                if ((flags & 1) != 0 || frameCount == 0) {
                    Bundle b = new Bundle();
                    b.putInt(MediaCodec.PARAMETER_KEY_REQUEST_SYNC_FRAME, 0);
                    try {
                        codec.setParameters(b);
                    } catch (Throwable ignored) {
                    }
                }

                // Drain any pending codec-config buffers before queuing input.
                int preIdx;
                while ((preIdx = codec.dequeueOutputBuffer(info, 0)) >= 0) {
                    ByteBuffer ob = codec.getOutputBuffer(preIdx);
                    if (ob != null && info.size > 0 && (info.flags & MediaCodec.BUFFER_FLAG_CODEC_CONFIG) != 0) {
                        byte[] cfg = copyBuffer(ob, info);
                        List<byte[]> nals = splitAnnexBNals(cfg);
                        for (byte[] nal : nals) {
                            if (nal.length == 0) continue;
                            int nt = nal[0] & 0x1F;
                            if (nt == 7) cachedSps = nal;
                            else if (nt == 8) cachedPps = nal;
                        }
                    }
                    codec.releaseOutputBuffer(preIdx, false);
                }

                int inIdx = codec.dequeueInputBuffer(50_000);
                if (inIdx < 0) {
                    writeLe32(out, -5);
                    writeLe32(out, 0);
                    writeLe16(out, 0);
                    writeLe16(out, 0);
                    writeLe32(out, 0);
                    out.flush();
                    continue;
                }

                Image img = codec.getInputImage(inIdx);
                if (img != null && img.getFormat() == ImageFormat.YUV_420_888) {
                    fillInputImageFromNv12(img, frameBuf, width, height);
                    codec.queueInputBuffer(inIdx, 0, frameBytes, ptsUs,
                            ((flags & 1) != 0 || frameCount == 0) ? MediaCodec.BUFFER_FLAG_KEY_FRAME : 0);
                } else {
                    ByteBuffer ib = codec.getInputBuffer(inIdx);
                    if (ib == null || ib.capacity() < frameBytes) {
                        codec.queueInputBuffer(inIdx, 0, 0, ptsUs, 0);
                        writeLe32(out, -6);
                        writeLe32(out, 0);
                        writeLe16(out, 0);
                        writeLe16(out, 0);
                        writeLe32(out, 0);
                        out.flush();
                        continue;
                    }
                    ib.clear();
                    ib.put(frameBuf, 0, frameBytes);
                    codec.queueInputBuffer(inIdx, 0, frameBytes, ptsUs,
                            ((flags & 1) != 0 || frameCount == 0) ? MediaCodec.BUFFER_FLAG_KEY_FRAME : 0);
                }

                byte[] avccPayload = null;
                boolean isKeyframe = false;
                long waitDeadlineNs = System.nanoTime() + 120_000_000L; // 120ms max per frame
                while (System.nanoTime() < waitDeadlineNs) {
                    int outIdx = codec.dequeueOutputBuffer(info, 15_000);
                    if (outIdx == MediaCodec.INFO_TRY_AGAIN_LATER
                            || outIdx == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED
                            || outIdx == MediaCodec.INFO_OUTPUT_BUFFERS_CHANGED) {
                        if (outIdx == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                            MediaFormat ofmt = codec.getOutputFormat();
                            ByteBuffer csd0 = ofmt.getByteBuffer("csd-0");
                            ByteBuffer csd1 = ofmt.getByteBuffer("csd-1");
                            if (csd0 != null) {
                                for (byte[] nal : splitAnnexBNals(copyRemaining(csd0))) {
                                    if (nal.length > 0 && (nal[0] & 0x1F) == 7) cachedSps = nal;
                                }
                            }
                            if (csd1 != null) {
                                for (byte[] nal : splitAnnexBNals(copyRemaining(csd1))) {
                                    if (nal.length > 0 && (nal[0] & 0x1F) == 8) cachedPps = nal;
                                }
                            }
                        }
                        continue;
                    }
                    if (outIdx < 0) continue;

                    ByteBuffer ob = codec.getOutputBuffer(outIdx);
                    byte[] raw = (ob != null && info.size > 0) ? copyBuffer(ob, info) : new byte[0];
                    int outBufFlags = info.flags;
                    codec.releaseOutputBuffer(outIdx, false);

                    List<byte[]> nals = splitAnnexBNals(raw);
                    if ((outBufFlags & MediaCodec.BUFFER_FLAG_CODEC_CONFIG) != 0) {
                        for (byte[] nal : nals) {
                            if (nal.length == 0) continue;
                            int nt = nal[0] & 0x1F;
                            if (nt == 7) cachedSps = nal;
                            else if (nt == 8) cachedPps = nal;
                        }
                        continue;
                    }

                    int avccTotal = 0;
                    List<byte[]> vclNals = new ArrayList<>(nals.size());
                    for (byte[] nal : nals) {
                        if (nal.length == 0) continue;
                        int nt = nal[0] & 0x1F;
                        if (nt == 7) {
                            cachedSps = nal;
                            continue;
                        }
                        if (nt == 8) {
                            cachedPps = nal;
                            continue;
                        }
                        if (nt == 5) {
                            isKeyframe = true;
                        }
                        vclNals.add(nal);
                        avccTotal += 4 + nal.length;
                    }
                    if ((outBufFlags & MediaCodec.BUFFER_FLAG_KEY_FRAME) != 0) {
                        isKeyframe = true;
                    }
                    if (avccTotal > 0) {
                        avccPayload = new byte[avccTotal];
                        int pos = 0;
                        for (byte[] nal : vclNals) {
                            int len = nal.length;
                            avccPayload[pos] = (byte) ((len >>> 24) & 0xFF);
                            avccPayload[pos + 1] = (byte) ((len >>> 16) & 0xFF);
                            avccPayload[pos + 2] = (byte) ((len >>> 8) & 0xFF);
                            avccPayload[pos + 3] = (byte) (len & 0xFF);
                            System.arraycopy(nal, 0, avccPayload, pos + 4, len);
                            pos += 4 + len;
                        }
                        break;
                    }
                }

                if (avccPayload == null || cachedSps == null || cachedPps == null) {
                    writeLe32(out, -7);
                    writeLe32(out, 0);
                    writeLe16(out, 0);
                    writeLe16(out, 0);
                    writeLe32(out, 0);
                    out.flush();
                    continue;
                }

                frameCount++;
                if (frameCount == 1 || (frameCount % 300) == 0) {
                    Log.i(TAG, "HostVideoEncoder encoded frame #" + frameCount
                            + " (" + width + "x" + height + ", idr=" + isKeyframe
                            + ", bytes=" + avccPayload.length + ")");
                }
                if (CarPlayTrace.isEnabled() && (frameCount == 1 || isKeyframe || (frameCount % 120) == 0)) {
                    CarPlayTrace.log("VENC_H264", "TX", frameCount == 1 ? "FIRST_FRAME" : (isKeyframe ? "IDR_FRAME" : "STATS"),
                            "frame=" + frameCount + " size=" + width + "x" + height
                                    + " idr=" + isKeyframe + " avccBytes=" + avccPayload.length
                                    + " spsBytes=" + cachedSps.length + " ppsBytes=" + cachedPps.length);
                    if (frameCount == 1) {
                        CarPlayTrace.logBytes("VENC_H264", "INFO", "SPS", "MediaCodec", cachedSps, cachedSps.length, "");
                        CarPlayTrace.logBytes("VENC_H264", "INFO", "PPS", "MediaCodec", cachedPps, cachedPps.length, "");
                    }
                }

                writeLe32(out, 0);
                writeLe32(out, isKeyframe ? 1 : 0);
                writeLe16(out, cachedSps.length);
                writeLe16(out, cachedPps.length);
                writeLe32(out, avccPayload.length);
                out.write(cachedSps);
                out.write(cachedPps);
                out.write(avccPayload);
                out.flush();
            }
            Log.i(TAG, "HostVideoEncoder session closed after " + frameCount + " frames");
            if (CarPlayTrace.isEnabled()) {
                CarPlayTrace.log("VENC_H264", "INFO", "SESSION_CLOSED", "frames=" + frameCount);
            }
        } catch (Throwable t) {
            Log.w(TAG, "HostVideoEncoder session ended", t);
        } finally {
            if (codec != null) {
                try {
                    codec.stop();
                } catch (Throwable ignored) {
                }
                try {
                    codec.release();
                } catch (Throwable ignored) {
                }
            }
        }
    }

    private static void fillInputImageFromNv12(Image img, byte[] nv12, int width, int height) {
        Image.Plane[] planes = img.getPlanes();
        ByteBuffer yBuf = planes[0].getBuffer();
        int yRowStride = planes[0].getRowStride();
        if (yRowStride == width) {
            yBuf.position(0);
            yBuf.put(nv12, 0, width * height);
        } else {
            for (int r = 0; r < height; r++) {
                yBuf.position(r * yRowStride);
                yBuf.put(nv12, r * width, width);
            }
        }

        ByteBuffer uBuf = planes[1].getBuffer();
        ByteBuffer vBuf = planes[2].getBuffer();
        int uRowStride = planes[1].getRowStride();
        int vRowStride = planes[2].getRowStride();
        int uvPixelStride = planes[1].getPixelStride();
        int uvW = width / 2;
        int uvH = height / 2;
        int uvSrcBase = width * height;

        if (uvPixelStride == 2 && uRowStride == vRowStride && uvW > 0 && uvH > 0
                && uBuf.capacity() >= (uRowStride * (uvH - 1) + width - 1)
                && vBuf.capacity() >= (vRowStride * (uvH - 1) + width - 1)) {
            // Probe whether planes[1] (U) and planes[2] (V) are standard interleaved NV12 (vBuf == uBuf + 1),
            // as used by Qualcomm c2.qti.avc.encoder at 1080p / 2560x1440@60, avoiding 1.84M per-byte JNI puts/frame.
            vBuf.put(0, (byte) 0x11);
            uBuf.put(1, (byte) 0x22);
            if (vBuf.get(0) == (byte) 0x22) {
                int uvTotal = width * uvH;
                if (uRowStride == width) {
                    uBuf.position(0);
                    uBuf.put(nv12, uvSrcBase, uvTotal - 1);
                    vBuf.put(uvTotal - 2, nv12[uvSrcBase + uvTotal - 1]);
                } else {
                    for (int r = 0; r < uvH; r++) {
                        int srcOff = uvSrcBase + r * width;
                        uBuf.position(r * uRowStride);
                        uBuf.put(nv12, srcOff, width - 1);
                        vBuf.put(r * vRowStride + width - 2, nv12[srcOff + width - 1]);
                    }
                }
                return;
            }
        }

        if (uvPixelStride == 1) {
            for (int r = 0; r < uvH; r++) {
                int srcOff = uvSrcBase + r * width;
                int uRow = r * uRowStride;
                int vRow = r * vRowStride;
                for (int c = 0; c < uvW; c++) {
                    uBuf.put(uRow + c, nv12[srcOff + (c << 1)]);
                    vBuf.put(vRow + c, nv12[srcOff + (c << 1) + 1]);
                }
            }
        } else {
            for (int r = 0; r < uvH; r++) {
                int srcOff = uvSrcBase + r * width;
                int uRow = r * uRowStride;
                int vRow = r * vRowStride;
                for (int c = 0; c < uvW; c++) {
                    int dstCol = c * uvPixelStride;
                    uBuf.put(uRow + dstCol, nv12[srcOff + (c << 1)]);
                    vBuf.put(vRow + dstCol, nv12[srcOff + (c << 1) + 1]);
                }
            }
        }
    }

    private static byte[] copyBuffer(ByteBuffer ob, MediaCodec.BufferInfo info) {
        ByteBuffer dup = ob.duplicate();
        dup.position(info.offset);
        dup.limit(info.offset + info.size);
        byte[] out = new byte[info.size];
        dup.get(out);
        return out;
    }

    private static byte[] copyRemaining(ByteBuffer bb) {
        ByteBuffer dup = bb.duplicate();
        byte[] out = new byte[dup.remaining()];
        dup.get(out);
        return out;
    }

    private static List<byte[]> splitAnnexBNals(byte[] data) {
        List<byte[]> nals = new ArrayList<>(4);
        int n = data.length;
        int nalStart = -1;
        int i = 0;
        while (i < n) {
            int scLen = 0;
            if (i + 3 < n && data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 0 && data[i + 3] == 1) {
                scLen = 4;
            } else if (i + 2 < n && data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
                scLen = 3;
            }
            if (scLen > 0) {
                if (nalStart >= 0 && i > nalStart) {
                    int len = i - nalStart;
                    byte[] nal = new byte[len];
                    System.arraycopy(data, nalStart, nal, 0, len);
                    nals.add(nal);
                }
                i += scLen;
                nalStart = i;
            } else {
                i++;
            }
        }
        if (nalStart >= 0 && n > nalStart) {
            int len = n - nalStart;
            byte[] nal = new byte[len];
            System.arraycopy(data, nalStart, nal, 0, len);
            nals.add(nal);
        } else if (nalStart < 0 && n > 0) {
            nals.add(data);
        }
        return nals;
    }
}

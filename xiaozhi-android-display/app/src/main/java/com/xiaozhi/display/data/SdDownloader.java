package com.xiaozhi.display.data;

import android.content.ContentResolver;
import android.content.ContentValues;
import android.content.Context;
import android.media.MediaScannerConnection;
import android.net.Uri;
import android.os.Build;
import android.os.Environment;
import android.provider.MediaStore;
import android.webkit.MimeTypeMap;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.util.Locale;

/**
 * 把下位机 SD 卡里的文件下载到手机公共目录，并在完成后让相册可见：
 *
 *   Android 10+ ：走 MediaStore。图片/视频写入 DCIM/Xiaozhi，插入即入库，相册可直接看到；
 *                 其它文件写入 Download/Xiaozhi。
 *   Android 9-  ：直接写公共目录（DCIM/Xiaozhi 或 Download/Xiaozhi），
 *                 再用 MediaScannerConnection 通知系统扫描（插入相册）。
 *
 * 下载过程通过 {@link Progress} 回调已下载字节数，供界面显示真实百分比。
 */
public final class SdDownloader {

    /** 下载结果：完整路径 + 媒体库 Uri */
    public static final class Result {
        private final String displayPath;
        private final Uri uri;

        Result(String displayPath, Uri uri) {
            this.displayPath = displayPath;
            this.uri = uri;
        }

        /** 例如 /storage/emulated/0/DCIM/Xiaozhi/20260101_120000.jpg */
        public String getDisplayPath() {
            return displayPath;
        }

        public Uri getUri() {
            return uri;
        }
    }

    /** 进度回调（子线程触发）：total <= 0 表示服务端没给长度 */
    public interface Progress {
        void onProgress(long downloaded, long total);
    }

    private static final int CONNECT_TIMEOUT_MS = 8000;
    /** 单个文件可能几十 MB，读超时留足 */
    private static final int READ_TIMEOUT_MS = 60000;
    private static final String SUB_DIR = "Xiaozhi";

    private SdDownloader() {
    }

    public static Result download(Context context, String baseUrl, SdEntry entry, Progress progress)
            throws IOException {
        String name = safeName(entry.getName());
        String mime = guessMime(name);
        boolean media = mime.startsWith("image/") || mime.startsWith("video/");

        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            return downloadToMediaStore(context, baseUrl, entry, name, mime, media, progress);
        }
        return downloadToPublicDir(context, baseUrl, entry, name, mime, media, progress);
    }

    // ------------------------------------------------------------------
    // Android 10+：MediaStore（写 DCIM/Xiaozhi 或 Download/Xiaozhi）
    // ------------------------------------------------------------------

    private static Result downloadToMediaStore(Context context, String baseUrl, SdEntry entry,
                                               String name, String mime, boolean media,
                                               Progress progress) throws IOException {
        ContentResolver cr = context.getContentResolver();
        Uri collection;
        String relativePath;
        if (mime.startsWith("image/")) {
            collection = MediaStore.Images.Media.EXTERNAL_CONTENT_URI;
            relativePath = Environment.DIRECTORY_DCIM + "/" + SUB_DIR;
        } else if (mime.startsWith("video/")) {
            collection = MediaStore.Video.Media.EXTERNAL_CONTENT_URI;
            relativePath = Environment.DIRECTORY_DCIM + "/" + SUB_DIR;
        } else {
            collection = MediaStore.Downloads.EXTERNAL_CONTENT_URI;
            relativePath = Environment.DIRECTORY_DOWNLOADS + "/" + SUB_DIR;
        }

        ContentValues values = new ContentValues();
        values.put(MediaStore.MediaColumns.DISPLAY_NAME, name);
        values.put(MediaStore.MediaColumns.MIME_TYPE, mime);
        values.put(MediaStore.MediaColumns.RELATIVE_PATH, relativePath);
        values.put(MediaStore.MediaColumns.IS_PENDING, 1);

        Uri uri = cr.insert(collection, values);
        if (uri == null) {
            throw new IOException("无法在媒体库创建文件（目录 " + relativePath + "）");
        }

        try (OutputStream out = cr.openOutputStream(uri)) {
            if (out == null) {
                throw new IOException("无法打开输出流");
            }
            copyFromDevice(baseUrl, entry, out, progress);
        } catch (IOException | RuntimeException e) {
            // 失败时删除占位记录，避免留下 0 字节的残片
            try {
                cr.delete(uri, null, null);
            } catch (Exception ignored) {
                // 忽略清理失败
            }
            throw e instanceof IOException ? (IOException) e : new IOException(e);
        }

        ContentValues done = new ContentValues();
        done.put(MediaStore.MediaColumns.IS_PENDING, 0);
        try {
            cr.update(uri, done, null, null);
        } catch (Exception ignored) {
            // 少数机型 update 失败也能看到文件，不阻断下载
        }

        String path = Environment.getExternalStorageDirectory().getAbsolutePath()
                + "/" + relativePath + "/" + name;
        return new Result(path, uri);
    }

    // ------------------------------------------------------------------
    // Android 9 及以下：直接写公共目录 + 通知媒体扫描
    // ------------------------------------------------------------------

    private static Result downloadToPublicDir(Context context, String baseUrl, SdEntry entry,
                                              String name, String mime, boolean media,
                                              Progress progress) throws IOException {
        String type = media ? Environment.DIRECTORY_DCIM : Environment.DIRECTORY_DOWNLOADS;
        File dir = new File(Environment.getExternalStoragePublicDirectory(type), SUB_DIR);
        if (!dir.exists() && !dir.mkdirs()) {
            throw new IOException("无法创建目录 " + dir.getAbsolutePath());
        }

        File target = uniqueFile(dir, name);
        try (OutputStream out = new FileOutputStream(target)) {
            copyFromDevice(baseUrl, entry, out, progress);
        } catch (IOException e) {
            //noinspection ResultOfMethodCallIgnored
            target.delete();
            throw e;
        }

        // 通知系统扫描：相册/下载列表里立刻能看到（即“插入相册”）
        try {
            MediaScannerConnection.scanFile(context.getApplicationContext(),
                    new String[]{target.getAbsolutePath()}, new String[]{mime}, null);
        } catch (Exception ignored) {
            // 扫描失败不影响文件本身
        }

        return new Result(target.getAbsolutePath(), Uri.fromFile(target));
    }

    // ------------------------------------------------------------------

    /** 从 /download?path= 流式拉取并写入 out */
    private static void copyFromDevice(String baseUrl, SdEntry entry, OutputStream out,
                                       Progress progress) throws IOException {
        String url = XiaozhiApi.downloadUrl(baseUrl, entry.getPath());
        HttpURLConnection conn = null;
        try {
            conn = (HttpURLConnection) new URL(url).openConnection();
            conn.setConnectTimeout(CONNECT_TIMEOUT_MS);
            conn.setReadTimeout(READ_TIMEOUT_MS);
            conn.setRequestMethod("GET");
            conn.setRequestProperty("Connection", "close");
            int code = conn.getResponseCode();
            if (code != HttpURLConnection.HTTP_OK) {
                throw new IOException("HTTP " + code);
            }
            long total = conn.getContentLengthLong();
            if (total <= 0) {
                total = entry.getSize();
            }

            /* 板子按 16 KB 分块发送，手机侧用 64 KB 缓冲一次多收几块，
             * 减少读循环次数（实测对 1 MB/s 左右的局域网下载有明显帮助） */
            byte[] buf = new byte[65536];
            long done = 0;
            int n;
            try (InputStream in = conn.getInputStream()) {
                while ((n = in.read(buf)) > 0) {
                    out.write(buf, 0, n);
                    done += n;
                    if (progress != null) {
                        progress.onProgress(done, total);
                    }
                }
            }
            out.flush();
        } finally {
            if (conn != null) {
                conn.disconnect();
            }
        }
    }

    /** 去掉路径分隔符等非法字符 */
    private static String safeName(String raw) {
        String name = raw == null ? "" : raw.trim();
        int slash = Math.max(name.lastIndexOf('/'), name.lastIndexOf('\\'));
        if (slash >= 0 && slash < name.length() - 1) {
            name = name.substring(slash + 1);
        }
        name = name.replaceAll("[\\\\/:*?\"<>|\\p{Cntrl}]", "_");
        if (name.isEmpty() || ".".equals(name) || "..".equals(name)) {
            name = "download_" + System.currentTimeMillis();
        }
        return name;
    }

    /** 同名文件自动加 (1)(2)…，避免覆盖 */
    private static File uniqueFile(File dir, String name) {
        File f = new File(dir, name);
        if (!f.exists()) {
            return f;
        }
        int dot = name.lastIndexOf('.');
        String base = dot > 0 ? name.substring(0, dot) : name;
        String ext = dot > 0 ? name.substring(dot) : "";
        for (int i = 1; i < 1000; i++) {
            File candidate = new File(dir, base + "(" + i + ")" + ext);
            if (!candidate.exists()) {
                return candidate;
            }
        }
        return new File(dir, base + "_" + System.currentTimeMillis() + ext);
    }

    private static String guessMime(String name) {
        int dot = name.lastIndexOf('.');
        String ext = dot >= 0 ? name.substring(dot + 1).toLowerCase(Locale.US) : "";
        switch (ext) {
            case "jpg":
            case "jpeg":
                return "image/jpeg";
            case "png":
                return "image/png";
            case "webp":
                return "image/webp";
            case "gif":
                return "image/gif";
            case "bmp":
                return "image/bmp";
            case "heic":
            case "heif":
                return "image/heic";
            case "mp4":
                return "video/mp4";
            case "m4v":
                return "video/x-m4v";
            case "mov":
                return "video/quicktime";
            case "3gp":
                return "video/3gpp";
            case "mkv":
                return "video/x-matroska";
            case "avi":
                return "video/x-msvideo";
            case "ts":
                return "video/mp2t";
            case "wav":
                return "audio/wav";
            case "mp3":
                return "audio/mpeg";
            case "aac":
                return "audio/aac";
            case "txt":
            case "log":
                return "text/plain";
            case "json":
                return "application/json";
            default:
                break;
        }
        String mime = MimeTypeMap.getSingleton().getMimeTypeFromExtension(ext);
        return mime == null ? "application/octet-stream" : mime;
    }
}

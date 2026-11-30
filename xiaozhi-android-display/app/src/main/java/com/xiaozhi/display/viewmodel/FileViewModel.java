package com.xiaozhi.display.viewmodel;

import android.content.Context;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;

import androidx.lifecycle.LiveData;
import androidx.lifecycle.MutableLiveData;
import androidx.lifecycle.ViewModel;

import com.xiaozhi.display.data.SdDownloader;
import com.xiaozhi.display.data.SdEntry;
import com.xiaozhi.display.data.XiaozhiApi;

import java.util.List;
import java.util.Locale;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/**
 * SD 文件浏览 ViewModel：进入某目录时在子线程拉取列表；
 * 点文件时在子线程下载，并通过 progress/progressText 把真实进度回传给界面。
 */
public class FileViewModel extends ViewModel {

    /** 未在下载 */
    public static final int PROGRESS_IDLE = -1;

    /** 实时速率采样窗口：太密会让数字乱跳，太疏又感觉不到变化 */
    private static final long SPEED_WINDOW_MS = 200L;
    /** 指数平滑系数：新样本占比，越小越平滑 */
    private static final double SPEED_ALPHA = 0.4;

    private final MutableLiveData<List<SdEntry>> entries = new MutableLiveData<>();
    private final MutableLiveData<String> currentDir = new MutableLiveData<>("");
    private final MutableLiveData<Boolean> loading = new MutableLiveData<>(false);
    private final MutableLiveData<Event<String>> toast = new MutableLiveData<>();

    /** 下载进度：PROGRESS_IDLE 表示空闲，其余为 0..100 */
    private final MutableLiveData<Integer> progress = new MutableLiveData<>(PROGRESS_IDLE);
    private final MutableLiveData<String> progressText = new MutableLiveData<>("");

    private final Handler mainHandler = new Handler(Looper.getMainLooper());
    private final ExecutorService executor = Executors.newSingleThreadExecutor();
    private volatile int generation;
    private volatile boolean downloading;
    private volatile boolean deleting;

    /* 实时速率统计（只在下载线程里读写） */
    private long sampleDone;
    private long sampleMs;
    private long startMs;
    private double speedBps;
    private int lastPct = -1;

    public LiveData<List<SdEntry>> getEntries() {
        return entries;
    }

    public LiveData<String> getCurrentDir() {
        return currentDir;
    }

    public LiveData<Boolean> getLoading() {
        return loading;
    }

    public LiveData<Event<String>> getToast() {
        return toast;
    }

    public LiveData<Integer> getProgress() {
        return progress;
    }

    public LiveData<String> getProgressText() {
        return progressText;
    }

    /** 是否正在下载（界面用来屏蔽重复点击） */
    public boolean isDownloading() {
        return downloading;
    }

    /** 是否正在删除（界面用来屏蔽重复操作） */
    public boolean isDeleting() {
        return deleting;
    }

    public void load(String baseUrl, String dir) {
        final int gen = ++generation;
        final String target = dir == null ? "" : dir;
        loading.postValue(true);
        executor.execute(() -> {
            try {
                List<SdEntry> list = XiaozhiApi.fetchList(baseUrl, target);
                if (gen != generation) {
                    return;
                }
                currentDir.postValue(target);
                entries.postValue(list);
            } catch (Exception e) {
                if (gen != generation) {
                    return;
                }
                entries.postValue(java.util.Collections.emptyList());
                mainHandler.post(() -> toast.setValue(new Event<>("读取目录失败：" + e.getMessage())));
            } finally {
                if (gen == generation) {
                    loading.postValue(false);
                }
            }
        });
    }

    /**
     * 下载单个文件到手机公共目录（图片/视频会插入相册）。
     * 完成/失败都通过 toast 通知，完成时带上完整路径。
     */
    public void download(Context appContext, String baseUrl, SdEntry entry) {
        if (downloading) {
            mainHandler.post(() -> toast.setValue(new Event<>("正在下载，请稍候…")));
            return;
        }
        downloading = true;
        progress.postValue(0);
        progressText.postValue("准备下载：" + entry.getName());

        resetSpeedStats();

        executor.execute(() -> {
            try {
                SdDownloader.Result result = SdDownloader.download(appContext, baseUrl, entry,
                        (done, total) -> onDownloadProgress(entry.getName(), done, total));
                long costMs = Math.max(1, SystemClock.elapsedRealtime() - startMs);
                progress.postValue(100);
                progressText.postValue(String.format(Locale.US, "下载完成：%s（平均 %s，耗时 %s）",
                        result.getDisplayPath(), speedText(averageBps()), durationText(costMs)));
                mainHandler.post(() -> toast.setValue(
                        new Event<>("下载完成，已保存到：\n" + result.getDisplayPath())));
            } catch (Exception e) {
                progress.postValue(PROGRESS_IDLE);
                progressText.postValue("");
                String msg = e.getMessage() == null ? e.toString() : e.getMessage();
                mainHandler.post(() -> toast.setValue(new Event<>("下载失败：" + msg)));
            } finally {
                downloading = false;
            }
        });
    }

    /**
     * 删除文件或目录（目录由下位机递归删除其中全部文件与子目录），完成后刷新当前目录。
     * 与下载共用单线程 executor，不会和下载抢 SD 卡。
     */
    public void delete(String baseUrl, SdEntry entry) {
        if (deleting) {
            mainHandler.post(() -> toast.setValue(new Event<>("正在删除，请稍候…")));
            return;
        }
        if (downloading) {
            mainHandler.post(() -> toast.setValue(new Event<>("正在下载，请稍候…")));
            return;
        }
        deleting = true;
        final String target = entry.getPath();
        final String name = entry.getName();
        final boolean isDir = entry.isDir();
        mainHandler.post(() -> toast.setValue(new Event<>("正在删除：" + name)));

        executor.execute(() -> {
            try {
                int n = XiaozhiApi.deletePath(baseUrl, target);
                String msg = isDir ? ("已删除目录 " + name + "（共 " + n + " 项）")
                        : ("已删除文件 " + name);
                mainHandler.post(() -> toast.setValue(new Event<>(msg)));
            } catch (Exception e) {
                String msg = e.getMessage() == null ? e.toString() : e.getMessage();
                mainHandler.post(() -> toast.setValue(new Event<>("删除失败：" + msg)));
            } finally {
                deleting = false;
                /* 页面已销毁（onCleared 关掉了 executor）时不要再排刷新任务 */
                if (!executor.isShutdown()) {
                    String dir = currentDir.getValue();
                    load(baseUrl, dir == null ? "" : dir);
                }
            }
        });
    }

    private void resetSpeedStats() {
        sampleDone = 0L;
        sampleMs = 0L;
        startMs = SystemClock.elapsedRealtime();
        speedBps = 0d;
        lastPct = -1;
    }

    /**
     * 进度回调（下载线程）：每 SPEED_WINDOW_MS 采样一次，用区间字节数算出瞬时速率，
     * 再做指数平滑，避免界面上的 MB/s 数字来回跳。
     */
    private void onDownloadProgress(String name, long done, long total) {
        long now = SystemClock.elapsedRealtime();
        int pct = total > 0 ? (int) Math.min(100, done * 100 / total) : 0;
        boolean finished = total > 0 && done >= total;

        if (sampleMs == 0L) {
            // 第一块数据：只建立基准点，不算速率
            sampleMs = now;
            sampleDone = done;
            lastPct = pct;
            progress.postValue(pct);
            progressText.postValue(formatProgress(name, done, total, pct));
            return;
        }

        long dt = now - sampleMs;
        if (dt < SPEED_WINDOW_MS && !finished) {
            return;
        }
        if (dt > 0) {
            double inst = (done - sampleDone) * 1000d / dt;
            speedBps = speedBps <= 0d ? inst : speedBps * (1 - SPEED_ALPHA) + inst * SPEED_ALPHA;
            sampleDone = done;
            sampleMs = now;
        }

        if (pct != lastPct || finished) {
            progress.postValue(pct);
            lastPct = pct;
        }
        progressText.postValue(formatProgress(name, done, total, pct));
    }

    private double averageBps() {
        long costMs = SystemClock.elapsedRealtime() - startMs;
        if (costMs <= 0 || sampleDone <= 0) {
            return speedBps;
        }
        return sampleDone * 1000d / costMs;
    }

    private String formatProgress(String name, long done, long total, int pct) {
        String speed = speedText(speedBps);
        if (total > 0) {
            return String.format(Locale.US, "下载中 %d%% · %s · %s / %s · %s",
                    pct, speed, sizeText(done), sizeText(total), name);
        }
        return String.format(Locale.US, "下载中 %s · %s · %s", speed, sizeText(done), name);
    }

    /** 2024 KB/s → "2.0 MB/s"；低速时用 KB/s，避免出现 0.0 MB/s */
    private static String speedText(double bytesPerSecond) {
        double v = Math.max(0d, bytesPerSecond);
        if (v >= 1024d * 1024d) {
            return String.format(Locale.US, "%.1f MB/s", v / (1024d * 1024d));
        }
        if (v >= 1024d) {
            return String.format(Locale.US, "%.0f KB/s", v / 1024d);
        }
        return String.format(Locale.US, "%.0f B/s", v);
    }

    private static String durationText(long ms) {
        if (ms < 1000L) {
            return ms + " ms";
        }
        return String.format(Locale.US, "%.1f s", ms / 1000d);
    }

    private static String sizeText(long bytes) {
        double v = bytes;
        String[] unit = {"B", "KB", "MB", "GB"};
        int i = 0;
        while (v >= 1024.0 && i < unit.length - 1) {
            v /= 1024.0;
            i++;
        }
        return i == 0 ? bytes + " B" : String.format(Locale.US, "%.1f %s", v, unit[i]);
    }

    @Override
    protected void onCleared() {
        executor.shutdownNow();
        super.onCleared();
    }
}

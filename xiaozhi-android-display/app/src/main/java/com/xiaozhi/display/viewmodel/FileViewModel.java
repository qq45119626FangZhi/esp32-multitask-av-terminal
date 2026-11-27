package com.xiaozhi.display.viewmodel;

import android.content.Context;
import android.os.Handler;
import android.os.Looper;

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

        executor.execute(() -> {
            try {
                SdDownloader.Result result = SdDownloader.download(appContext, baseUrl, entry,
                        (done, total) -> {
                            int pct = total > 0 ? (int) Math.min(100, done * 100 / total) : 0;
                            progress.postValue(pct);
                            progressText.postValue(formatProgress(entry.getName(), done, total, pct));
                        });
                progress.postValue(100);
                progressText.postValue("下载完成：" + result.getDisplayPath());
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

    private static String formatProgress(String name, long done, long total, int pct) {
        if (total > 0) {
            return String.format(Locale.US, "下载中 %d%%（%s / %s）· %s",
                    pct, sizeText(done), sizeText(total), name);
        }
        return String.format(Locale.US, "下载中 %s · %s", sizeText(done), name);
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

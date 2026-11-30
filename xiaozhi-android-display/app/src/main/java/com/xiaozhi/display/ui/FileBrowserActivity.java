package com.xiaozhi.display.ui;

import android.Manifest;
import android.content.pm.PackageManager;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.view.View;
import android.widget.Toast;

import androidx.annotation.NonNull;
import androidx.appcompat.app.AlertDialog;
import androidx.appcompat.app.AppCompatActivity;
import androidx.core.app.ActivityCompat;
import androidx.core.content.ContextCompat;
import androidx.lifecycle.ViewModelProvider;
import androidx.recyclerview.widget.LinearLayoutManager;

import com.xiaozhi.display.R;
import com.xiaozhi.display.data.DeviceConfig;
import com.xiaozhi.display.data.SdEntry;
import com.xiaozhi.display.databinding.ActivityFileBrowserBinding;
import com.xiaozhi.display.viewmodel.Event;
import com.xiaozhi.display.viewmodel.FileViewModel;

import java.util.List;

/**
 * 二级页面：浏览板子 SD 卡目录。
 * 目录可点击进入下一级，「上一级」或系统返回键回到父目录；
 * 文件点击后在本页显示真实下载进度，下载完保存到相册/下载目录并 Toast 完整路径。
 */
public class FileBrowserActivity extends AppCompatActivity {

    private static final int REQ_STORAGE = 1001;
    /** 下载完成后进度条保留一会儿再收起 */
    private static final long HIDE_PROGRESS_DELAY_MS = 2500L;

    private ActivityFileBrowserBinding binding;
    private FileViewModel viewModel;
    private FileAdapter adapter;
    private String baseUrl;
    private SdEntry pendingDownload;

    private final Handler mainHandler = new Handler(Looper.getMainLooper());
    private final Runnable hideProgress = () -> {
        Integer p = viewModel.getProgress().getValue();
        if (p != null && p == 100) {
            binding.downloadBox.setVisibility(View.GONE);
            binding.tvDownload.setText("");
        }
    };

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        binding = ActivityFileBrowserBinding.inflate(getLayoutInflater());
        setContentView(binding.getRoot());

        baseUrl = DeviceConfig.getBaseUrl(this);
        viewModel = new ViewModelProvider(this).get(FileViewModel.class);

        adapter = new FileAdapter(new FileAdapter.OnEntryClick() {
            @Override
            public void onClick(SdEntry entry) {
                onEntryClick(entry);
            }

            @Override
            public void onLongClick(SdEntry entry) {
                confirmDelete(entry);
            }
        });
        binding.rvFiles.setLayoutManager(new LinearLayoutManager(this));
        binding.rvFiles.setAdapter(adapter);

        binding.btnUp.setOnClickListener(v -> goUp());
        binding.tvFooter.setText("来源：" + baseUrl + " · 点击进入/下载，长按删除");

        observeViewModel();
        viewModel.load(baseUrl, "");
    }

    private void observeViewModel() {
        viewModel.getEntries().observe(this, this::renderEntries);

        viewModel.getCurrentDir().observe(this, dir -> {
            String shown = getString(R.string.sd_root) + (dir == null || dir.isEmpty() ? "" : "/" + dir);
            binding.tvPath.setText(shown);
            binding.btnUp.setVisibility(dir == null || dir.isEmpty() ? View.INVISIBLE : View.VISIBLE);
        });

        viewModel.getLoading().observe(this, loading -> {
            boolean busy = Boolean.TRUE.equals(loading);
            binding.tvEmpty.setVisibility(busy || adapter.getItemCount() == 0 ? View.VISIBLE : View.GONE);
            if (busy) {
                binding.tvEmpty.setText(R.string.loading);
            }
        });

        viewModel.getToast().observe(this, event -> {
            String text = consume(event);
            if (text != null) {
                Toast.makeText(this, text, Toast.LENGTH_LONG).show();
            }
        });

        viewModel.getProgress().observe(this, p -> {
            int v = p == null ? FileViewModel.PROGRESS_IDLE : p;
            if (v == FileViewModel.PROGRESS_IDLE) {
                binding.downloadBox.setVisibility(View.GONE);
                return;
            }
            binding.downloadBox.setVisibility(View.VISIBLE);
            if (v >= 100) {
                binding.pbDownload.setIndeterminate(false);
                binding.pbDownload.setProgress(100);
                mainHandler.removeCallbacks(hideProgress);
                mainHandler.postDelayed(hideProgress, HIDE_PROGRESS_DELAY_MS);
            } else {
                binding.pbDownload.setIndeterminate(false);
                binding.pbDownload.setProgress(v);
            }
        });

        viewModel.getProgressText().observe(this, text ->
                binding.tvDownload.setText(text == null ? "" : text));
    }

    private void renderEntries(List<SdEntry> entries) {
        adapter.submit(entries);
        boolean empty = entries == null || entries.isEmpty();
        binding.tvEmpty.setVisibility(empty ? View.VISIBLE : View.GONE);
        if (empty) {
            binding.tvEmpty.setText(R.string.empty_dir);
        }
    }

    private String consume(Event<String> event) {
        return event == null ? null : event.getContentIfNotHandled();
    }

    private void onEntryClick(SdEntry entry) {
        if (entry.isDir()) {
            viewModel.load(baseUrl, entry.getPath());
        } else {
            download(entry);
        }
    }

    /** 长按条目：确认后删除。目录会连同其中所有文件与子目录一起删除。 */
    private void confirmDelete(SdEntry entry) {
        if (viewModel.isDeleting()) {
            Toast.makeText(this, "正在删除，请稍候…", Toast.LENGTH_SHORT).show();
            return;
        }
        if (viewModel.isDownloading()) {
            Toast.makeText(this, "正在下载，请稍候…", Toast.LENGTH_SHORT).show();
            return;
        }
        String message = entry.isDir()
                ? getString(R.string.delete_dir_message, entry.getName())
                : getString(R.string.delete_file_message, entry.getName());
        new AlertDialog.Builder(this)
                .setTitle(R.string.delete_title)
                .setMessage(message)
                .setNegativeButton(R.string.delete_cancel, null)
                .setPositiveButton(R.string.delete_action,
                        (dialog, which) -> viewModel.delete(baseUrl, entry))
                .show();
    }

    private void goUp() {
        String dir = viewModel.getCurrentDir().getValue();
        if (dir == null || dir.isEmpty()) {
            finish();
            return;
        }
        int idx = dir.lastIndexOf('/');
        viewModel.load(baseUrl, idx < 0 ? "" : dir.substring(0, idx));
    }

    @Override
    public void onBackPressed() {
        String dir = viewModel.getCurrentDir().getValue();
        if (dir != null && !dir.isEmpty()) {
            goUp();
        } else {
            super.onBackPressed();
        }
    }

    /** 下载文件：API 28 及以下先申请存储权限（使用时申请） */
    private void download(SdEntry entry) {
        if (viewModel.isDownloading()) {
            Toast.makeText(this, "正在下载，请稍候…", Toast.LENGTH_SHORT).show();
            return;
        }
        if (Build.VERSION.SDK_INT <= Build.VERSION_CODES.P
                && ContextCompat.checkSelfPermission(this, Manifest.permission.WRITE_EXTERNAL_STORAGE)
                != PackageManager.PERMISSION_GRANTED) {
            pendingDownload = entry;
            ActivityCompat.requestPermissions(this,
                    new String[]{Manifest.permission.WRITE_EXTERNAL_STORAGE}, REQ_STORAGE);
            return;
        }
        startDownload(entry);
    }

    private void startDownload(SdEntry entry) {
        mainHandler.removeCallbacks(hideProgress);
        viewModel.download(getApplicationContext(), baseUrl, entry);
    }

    @Override
    public void onRequestPermissionsResult(int requestCode, @NonNull String[] permissions,
                                           @NonNull int[] grantResults) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults);
        if (requestCode != REQ_STORAGE) {
            return;
        }
        boolean granted = grantResults.length > 0 && grantResults[0] == PackageManager.PERMISSION_GRANTED;
        if (granted && pendingDownload != null) {
            SdEntry entry = pendingDownload;
            pendingDownload = null;
            startDownload(entry);
        } else {
            pendingDownload = null;
            Toast.makeText(this, R.string.permission_storage_denied, Toast.LENGTH_SHORT).show();
        }
    }

    @Override
    protected void onDestroy() {
        mainHandler.removeCallbacks(hideProgress);
        super.onDestroy();
    }
}

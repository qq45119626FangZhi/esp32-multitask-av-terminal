package com.xiaozhi.display.ui;

import android.bluetooth.BluetoothAdapter;
import android.bluetooth.BluetoothManager;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.location.LocationManager;
import android.os.Build;
import android.os.Bundle;
import android.text.InputType;
import android.view.View;
import android.view.ViewGroup;
import android.widget.CheckBox;
import android.widget.EditText;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.Toast;

import androidx.annotation.NonNull;
import androidx.appcompat.app.AlertDialog;
import androidx.appcompat.app.AppCompatActivity;
import androidx.core.app.ActivityCompat;
import androidx.core.content.ContextCompat;
import androidx.lifecycle.ViewModelProvider;
import androidx.recyclerview.widget.LinearLayoutManager;

import com.xiaozhi.display.R;
import com.xiaozhi.display.databinding.ActivityWifiProvBinding;
import com.xiaozhi.display.prov.ProvQrPayload;
import com.xiaozhi.display.prov.ProvisioningClient;
import com.xiaozhi.display.prov.WifiEntry;
import com.xiaozhi.display.viewmodel.Event;
import com.xiaozhi.display.viewmodel.ProvViewModel;

import java.util.List;

/**
 * WiFi 配网页：
 *   1) 扫下位机屏幕上的二维码，拿到设备名与 pop；
 *   2) 通过 BLE 连接下位机，建立 security1 加密会话；
 *   3) 让下位机扫描 WiFi 并显示列表；
 *   4) 点某个 WiFi 输入名称/密码 → 下发给下位机（通知下位机联网）；
 *   5) 等待下位机回报已联网 / 失败。
 */
public class WifiProvActivity extends AppCompatActivity {

    private static final int REQ_BLE_PERMISSION = 3002;
    private static final int REQ_QR_SCAN = 3003;
    /** 「搜索附近设备」的扫描时长 */
    private static final long DEVICE_SCAN_MS = 6000L;

    private ActivityWifiProvBinding binding;
    private ProvViewModel viewModel;
    private WifiListAdapter adapter;
    private boolean busy;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        binding = ActivityWifiProvBinding.inflate(getLayoutInflater());
        setContentView(binding.getRoot());

        viewModel = new ViewModelProvider(this).get(ProvViewModel.class);

        adapter = new WifiListAdapter(this::askPassword);
        binding.rvWifi.setLayoutManager(new LinearLayoutManager(this));
        binding.rvWifi.setAdapter(adapter);

        binding.btnBack.setOnClickListener(v -> finish());
        binding.btnScanQr.setOnClickListener(v -> startQrScan());
        binding.btnSearch.setOnClickListener(v -> searchDevices());
        binding.btnRescanWifi.setOnClickListener(v -> {
            if (!busy) {
                setBusy(true);
                viewModel.rescanWifi();
            }
        });

        observeViewModel();
        ensureBlePermission();
    }

    private void observeViewModel() {
        viewModel.getStage().observe(this, text -> binding.tvStage.setText(text == null ? "" : text));

        viewModel.getWifiList().observe(this, list -> {
            adapter.submit(list);
            boolean empty = list == null || list.isEmpty();
            binding.tvEmpty.setVisibility(empty ? View.VISIBLE : View.GONE);
            binding.btnRescanWifi.setVisibility(empty ? View.GONE : View.VISIBLE);
        });

        viewModel.getIdle().observe(this, event -> {
            if (consume(event) != null) {
                setBusy(false);
            }
        });

        viewModel.getProvisioned().observe(this, event -> {
            ProvViewModel.ProvisionResult result = consume(event);
            if (result == null) {
                return;
            }
            setBusy(false);
            showProvisionResult(result);
        });

        viewModel.getProvisionFailed().observe(this, event -> {
            String reason = consume(event);
            if (reason == null) {
                return;
            }
            setBusy(false);
            binding.tvStage.setText("配网失败：" + reason);
            new AlertDialog.Builder(this)
                    .setTitle(R.string.wifi_prov_fail_title)
                    .setMessage(reason + "\n\n可以重新选择 WiFi 再试一次。")
                    .setPositiveButton("知道了", null)
                    .show();
        });

        viewModel.getError().observe(this, event -> {
            String message = consume(event);
            if (message == null) {
                return;
            }
            setBusy(false);
            binding.tvStage.setText(message);
            binding.btnRescanWifi.setVisibility(
                    adapter.getItemCount() > 0 ? View.VISIBLE : View.GONE);
            Toast.makeText(this, message, Toast.LENGTH_LONG).show();
        });

        viewModel.getDevices().observe(this, event -> {
            List<ProvisioningClient.Device> devices = consume(event);
            setBusy(false);
            showDevicePicker(devices);
        });
    }

    private <T> T consume(Event<T> event) {
        return event == null ? null : event.getContentIfNotHandled();
    }

    private void setBusy(boolean value) {
        busy = value;
        binding.pbBusy.setVisibility(value ? View.VISIBLE : View.GONE);
        binding.btnScanQr.setEnabled(!value);
        binding.btnSearch.setEnabled(!value);
        binding.btnRescanWifi.setEnabled(!value);
    }

    // ------------------------------------------------------------------
    // 权限与蓝牙状态
    // ------------------------------------------------------------------

    private void ensureBlePermission() {
        String[] required = ProvisioningClient.requiredPermissions();
        boolean granted = true;
        for (String p : required) {
            if (ContextCompat.checkSelfPermission(this, p) != PackageManager.PERMISSION_GRANTED) {
                granted = false;
                break;
            }
        }
        if (!granted) {
            ActivityCompat.requestPermissions(this, required, REQ_BLE_PERMISSION);
            return;
        }
        ensureBluetoothEnabled();
    }

    private void ensureBluetoothEnabled() {
        BluetoothManager bm = (BluetoothManager) getSystemService(Context.BLUETOOTH_SERVICE);
        BluetoothAdapter adapter = bm == null ? null : bm.getAdapter();
        if (adapter == null) {
            Toast.makeText(this, R.string.wifi_prov_no_bt, Toast.LENGTH_LONG).show();
            return;
        }
        if (!adapter.isEnabled()) {
            try {
                startActivity(new Intent(BluetoothAdapter.ACTION_REQUEST_ENABLE));
            } catch (Exception e) {
                Toast.makeText(this, "请先打开手机蓝牙", Toast.LENGTH_LONG).show();
            }
            return;
        }
        // Android 11 及以下：BLE 扫描依赖定位服务，关掉会扫不到设备
        if (Build.VERSION.SDK_INT <= Build.VERSION_CODES.R) {
            LocationManager lm = (LocationManager) getSystemService(Context.LOCATION_SERVICE);
            boolean locationOn = false;
            if (lm != null) {
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
                    locationOn = lm.isLocationEnabled();
                } else {
                    locationOn = lm.isProviderEnabled(LocationManager.GPS_PROVIDER)
                            || lm.isProviderEnabled(LocationManager.NETWORK_PROVIDER);
                }
            }
            if (!locationOn) {
                Toast.makeText(this, "请打开手机定位服务（Android 11 及以下扫描蓝牙需要）",
                        Toast.LENGTH_LONG).show();
            }
        }
    }

    @Override
    public void onRequestPermissionsResult(int requestCode, @NonNull String[] permissions,
                                           @NonNull int[] grantResults) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults);
        if (requestCode != REQ_BLE_PERMISSION) {
            return;
        }
        for (int result : grantResults) {
            if (result != PackageManager.PERMISSION_GRANTED) {
                Toast.makeText(this, R.string.wifi_prov_need_permission, Toast.LENGTH_LONG).show();
                finish();
                return;
            }
        }
        ensureBluetoothEnabled();
    }

    // ------------------------------------------------------------------
    // 扫码 / 搜索设备
    // ------------------------------------------------------------------

    private void startQrScan() {
        if (busy) {
            return;
        }
        try {
            startActivityForResult(new Intent(this, QrScanActivity.class), REQ_QR_SCAN);
        } catch (Exception e) {
            Toast.makeText(this, "无法打开相机：" + e.getMessage(), Toast.LENGTH_SHORT).show();
        }
    }

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        super.onActivityResult(requestCode, resultCode, data);
        if (requestCode != REQ_QR_SCAN || resultCode != RESULT_OK || data == null) {
            return;
        }
        String text = data.getStringExtra(QrScanActivity.EXTRA_QR_TEXT);
        ProvQrPayload payload = ProvQrPayload.parse(text);
        if (payload == null) {
            Toast.makeText(this, R.string.wifi_prov_bad_qr, Toast.LENGTH_LONG).show();
            return;
        }
        binding.tvDevice.setText(getString(R.string.wifi_prov_device, payload.name));
        setBusy(true);
        viewModel.connect(payload.name, payload.pop);
    }

    private void searchDevices() {
        if (busy) {
            return;
        }
        setBusy(true);
        viewModel.scanDevices(DEVICE_SCAN_MS);
    }

    private void showDevicePicker(List<ProvisioningClient.Device> devices) {
        if (devices == null || devices.isEmpty()) {
            Toast.makeText(this, R.string.wifi_prov_no_device, Toast.LENGTH_LONG).show();
            binding.tvStage.setText(R.string.wifi_prov_stage_idle);
            return;
        }
        final String[] names = new String[devices.size()];
        for (int i = 0; i < devices.size(); i++) {
            ProvisioningClient.Device d = devices.get(i);
            names[i] = d.name + "\n" + d.address;
        }
        new AlertDialog.Builder(this)
                .setTitle(R.string.wifi_prov_pick_device)
                .setItems(names, (dialog, which) -> {
                    ProvisioningClient.Device d = devices.get(which);
                    binding.tvDevice.setText(getString(R.string.wifi_prov_device, d.name));
                    setBusy(true);
                    viewModel.connectByAddress(d.address, d.name, ProvQrPayload.DEFAULT_POP);
                })
                .setNegativeButton(R.string.wifi_prov_cancel, null)
                .show();
    }

    // ------------------------------------------------------------------
    // 输入 WiFi 名称 / 密码
    // ------------------------------------------------------------------

    private void askPassword(WifiEntry entry) {
        if (busy) {
            return;
        }
        float density = getResources().getDisplayMetrics().density;
        int pad = (int) (16 * density);

        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setPadding(pad, pad, pad, 0);

        EditText etSsid = new EditText(this);
        etSsid.setHint(R.string.wifi_prov_ssid);
        etSsid.setInputType(InputType.TYPE_CLASS_TEXT);
        etSsid.setText(entry.getSsid());
        etSsid.setSelection(etSsid.getText().length());
        box.addView(etSsid, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        EditText etPass = new EditText(this);
        etPass.setHint(R.string.wifi_prov_pass);
        etPass.setInputType(InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_VARIATION_PASSWORD);
        box.addView(etPass, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        CheckBox cbShow = new CheckBox(this);
        cbShow.setText(R.string.wifi_prov_show_pass);
        cbShow.setTextColor(getColor(R.color.textSub));
        cbShow.setOnCheckedChangeListener((buttonView, checked) -> etPass.setInputType(
                checked
                        ? InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_VARIATION_VISIBLE_PASSWORD
                        : InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_VARIATION_PASSWORD));
        box.addView(cbShow);

        if (entry.isOpen()) {
            etPass.setVisibility(View.GONE);
            cbShow.setVisibility(View.GONE);
        }

        FrameLayout container = new FrameLayout(this);
        container.addView(box);

        AlertDialog dialog = new AlertDialog.Builder(this)
                .setTitle(getString(R.string.wifi_prov_password_title, entry.getSsid()))
                .setView(container)
                .setPositiveButton(R.string.wifi_prov_connect, null)
                .setNegativeButton(R.string.wifi_prov_cancel, null)
                .create();
        dialog.show();

        // 自己接管「连接」按钮，密码为空时不关闭弹窗
        dialog.getButton(AlertDialog.BUTTON_POSITIVE).setOnClickListener(v -> {
            String ssid = etSsid.getText().toString().trim();
            String password = etPass.getText().toString();
            if (ssid.isEmpty()) {
                Toast.makeText(this, R.string.wifi_prov_ssid_empty, Toast.LENGTH_SHORT).show();
                return;
            }
            if (!entry.isOpen() && password.isEmpty()) {
                Toast.makeText(this, R.string.wifi_prov_pass_empty, Toast.LENGTH_SHORT).show();
                return;
            }
            dialog.dismiss();
            setBusy(true);
            binding.tvStage.setText("正在连接 " + ssid + " …");
            viewModel.provision(ssid, password);
        });
    }

    // ------------------------------------------------------------------

    private void showProvisionResult(ProvViewModel.ProvisionResult result) {
        String title = result.confirmed
                ? getString(R.string.wifi_prov_success_title)
                : getString(R.string.wifi_prov_sent_title);
        StringBuilder msg = new StringBuilder();
        if (result.confirmed) {
            msg.append(getString(R.string.wifi_prov_success_msg, result.ssid));
            if (result.ip != null && !result.ip.isEmpty()) {
                msg.append("\nIP：").append(result.ip);
            }
        } else {
            msg.append(getString(R.string.wifi_prov_sent_msg, result.ssid));
        }
        binding.tvStage.setText(title);
        new AlertDialog.Builder(this)
                .setTitle(title)
                .setMessage(msg.toString())
                .setPositiveButton(R.string.wifi_prov_done, (d, w) -> finish())
                .setNegativeButton(R.string.wifi_prov_retry, null)
                .show();
    }
}

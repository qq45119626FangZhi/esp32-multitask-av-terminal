package com.xiaozhi.display.viewmodel;

import android.app.Application;

import androidx.annotation.NonNull;
import androidx.lifecycle.AndroidViewModel;
import androidx.lifecycle.LiveData;
import androidx.lifecycle.MutableLiveData;

import com.xiaozhi.display.prov.ProvisioningClient;
import com.xiaozhi.display.prov.WifiEntry;

import java.util.Collections;
import java.util.List;

/**
 * WiFi 配网页 ViewModel：把 BLE 连接/收发全部交给 {@link ProvisioningClient}
 * 的子线程，界面只订阅 LiveData。
 */
public class ProvViewModel extends AndroidViewModel {

    /** 配网结果事件 */
    public static final class ProvisionResult {
        public final String ssid;
        public final String ip;
        /** true = 设备明确回报已联网 */
        public final boolean confirmed;

        ProvisionResult(String ssid, String ip, boolean confirmed) {
            this.ssid = ssid;
            this.ip = ip;
            this.confirmed = confirmed;
        }
    }

    private final MutableLiveData<String> stage = new MutableLiveData<>("请扫描下位机屏幕上的二维码");
    private final MutableLiveData<List<WifiEntry>> wifiList =
            new MutableLiveData<>(Collections.emptyList());
    private final MutableLiveData<Event<ProvisionResult>> provisioned = new MutableLiveData<>();
    private final MutableLiveData<Event<String>> provisionFailed = new MutableLiveData<>();
    private final MutableLiveData<Event<String>> error = new MutableLiveData<>();
    private final MutableLiveData<Event<List<ProvisioningClient.Device>>> devices = new MutableLiveData<>();
    /** 一轮操作结束（扫描完 WiFi 等），界面恢复按钮 */
    private final MutableLiveData<Event<Boolean>> idle = new MutableLiveData<>();

    private final ProvisioningClient client;

    public ProvViewModel(@NonNull Application application) {
        super(application);
        client = new ProvisioningClient(application, new ProvisioningClient.Listener() {
            @Override
            public void onStage(String text) {
                stage.setValue(text);
            }

            @Override
            public void onWifiList(List<WifiEntry> list) {
                wifiList.setValue(list);
            }

            @Override
            public void onIdle() {
                idle.setValue(new Event<>(Boolean.TRUE));
            }

            @Override
            public void onProvisioned(String ssid, String ip, boolean confirmed) {
                provisioned.setValue(new Event<>(new ProvisionResult(ssid, ip, confirmed)));
            }

            @Override
            public void onProvisionFailed(String reason) {
                provisionFailed.setValue(new Event<>(reason));
            }

            @Override
            public void onError(String message) {
                error.setValue(new Event<>(message));
            }
        });
    }

    public LiveData<String> getStage() {
        return stage;
    }

    public LiveData<List<WifiEntry>> getWifiList() {
        return wifiList;
    }

    public LiveData<Event<ProvisionResult>> getProvisioned() {
        return provisioned;
    }

    public LiveData<Event<String>> getProvisionFailed() {
        return provisionFailed;
    }

    public LiveData<Event<String>> getError() {
        return error;
    }

    public LiveData<Event<List<ProvisioningClient.Device>>> getDevices() {
        return devices;
    }

    public LiveData<Event<Boolean>> getIdle() {
        return idle;
    }

    /** 扫到二维码后：按名字找设备 → 连接 → 协商密钥 → 扫描 WiFi */
    public void connect(String deviceName, String pop) {
        stage.setValue("正在搜索设备 " + deviceName + " …");
        wifiList.setValue(Collections.emptyList());
        client.connect(deviceName, pop);
    }

    /** 从「附近设备」列表点选 */
    public void connectByAddress(String address, String name, String pop) {
        stage.setValue("正在连接 " + (name == null ? address : name) + " …");
        wifiList.setValue(Collections.emptyList());
        client.connectByAddress(address, name, pop);
    }

    public void rescanWifi() {
        client.rescanWifi();
    }

    public void provision(String ssid, String password) {
        client.provision(ssid, password);
    }

    /** 兜底：搜索附近的 PROV_xxx 设备 */
    public void scanDevices(long durationMs) {
        stage.setValue("正在搜索附近的配网设备…");
        client.scanDevices(durationMs, list -> devices.setValue(new Event<>(list)));
    }

    @Override
    protected void onCleared() {
        client.close();
        super.onCleared();
    }
}

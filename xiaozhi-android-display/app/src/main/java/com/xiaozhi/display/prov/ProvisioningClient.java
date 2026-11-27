package com.xiaozhi.display.prov;

import android.bluetooth.BluetoothAdapter;
import android.bluetooth.BluetoothDevice;
import android.bluetooth.BluetoothGatt;
import android.bluetooth.BluetoothGattCallback;
import android.bluetooth.BluetoothGattCharacteristic;
import android.bluetooth.BluetoothGattService;
import android.bluetooth.BluetoothManager;
import android.bluetooth.BluetoothProfile;
import android.bluetooth.le.BluetoothLeScanner;
import android.bluetooth.le.ScanCallback;
import android.bluetooth.le.ScanResult;
import android.bluetooth.le.ScanSettings;
import android.content.Context;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.util.Log;

import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.List;
import java.util.UUID;
import java.util.concurrent.BlockingQueue;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.LinkedBlockingQueue;
import java.util.concurrent.TimeUnit;

import javax.crypto.Cipher;
import javax.crypto.spec.IvParameterSpec;
import javax.crypto.spec.SecretKeySpec;

/**
 * 下位机（ESP32）BLE 配网客户端，实现 ESP-IDF 标准配网协议：
 *
 *   BLE 服务 021a9004-0382-4aea-bff4-6b3f1c5adfb4
 *     …ff51  prov-session  建立 security1 会话（Curve25519 + AES-256-CTR）
 *     …ff50  prov-scan     让下位机扫描 WiFi 并取回列表
 *     …ff52  prov-config   下发 SSID/密码并应用，然后轮询连接状态
 *
 * 下位机的 sdkconfig 里没有开 CONFIG_WIFI_PROV_BLE_NOTIFY，所以每条请求写完后
 * 直接读同一个特征值拿响应。AES-CTR 的密钥流在整条连接上连续使用，因此所有
 * 请求/响应必须严格串行——本类用单线程 + 阻塞队列保证这一点。
 */
public class ProvisioningClient {

    private static final String TAG = "ProvisioningClient";

    public interface Listener {
        /** 阶段提示（显示在界面上） */
        void onStage(String text);

        /** 下位机扫描到的 WiFi 列表 */
        void onWifiList(List<WifiEntry> list);

        /** 一轮扫描/连接操作结束，界面可以恢复按钮与进度条 */
        void onIdle();

        /**
         * 配网结果。
         *
         * @param confirmed true = 设备明确回报已连上（ip 有效）；
         *                  false = 配置已下发但没等到结果（设备联网后会自动断蓝牙）
         */
        void onProvisioned(String ssid, String ip, boolean confirmed);

        /** WiFi 连接失败（密码错/找不到网络） */
        void onProvisionFailed(String reason);

        /** 其它错误（连接失败、协议异常等） */
        void onError(String message);
    }

    /** 扫描到的配网设备 */
    public static final class Device {
        public final String name;
        public final String address;

        Device(String name, String address) {
            this.name = name;
            this.address = address;
        }
    }

    public interface DeviceScanListener {
        void onDevices(List<Device> devices);
    }

    private static final UUID SERVICE_UUID =
            UUID.fromString("021a9004-0382-4aea-bff4-6b3f1c5adfb4");
    private static final UUID CHAR_SCAN =
            UUID.fromString("021aff50-0382-4aea-bff4-6b3f1c5adfb4");
    private static final UUID CHAR_SESSION =
            UUID.fromString("021aff51-0382-4aea-bff4-6b3f1c5adfb4");
    private static final UUID CHAR_CONFIG =
            UUID.fromString("021aff52-0382-4aea-bff4-6b3f1c5adfb4");

    private static final String DEFAULT_POP = "abcd1234";
    private static final String DEVICE_NAME_PREFIX = "PROV_";

    /** 每次最多取 4 条扫描结果，避免响应超过 BLE MTU 被截断 */
    private static final int SCAN_BATCH = 4;
    private static final long READ_TIMEOUT_MS = 8000;
    private static final long WRITE_TIMEOUT_MS = 10000;

    private static final int EV_SCAN_FOUND = 1;
    private static final int EV_CONNECTED = 2;
    private static final int EV_DISCONNECTED = 3;
    private static final int EV_MTU = 4;
    private static final int EV_SERVICES = 5;
    private static final int EV_WRITE = 6;
    private static final int EV_READ = 7;

    private static final class Ev {
        final int type;
        final int status;
        final int intValue;
        final byte[] data;
        final BluetoothDevice device;

        Ev(int type, int status, int intValue, byte[] data, BluetoothDevice device) {
            this.type = type;
            this.status = status;
            this.intValue = intValue;
            this.data = data;
            this.device = device;
        }
    }

    private final Context appContext;
    private final Listener listener;
    private final Handler mainHandler = new Handler(Looper.getMainLooper());
    private final ExecutorService worker = Executors.newSingleThreadExecutor(r -> {
        Thread t = new Thread(r, "prov-worker");
        t.setDaemon(true);
        return t;
    });
    private final BlockingQueue<Ev> events = new LinkedBlockingQueue<>();

    private BluetoothAdapter adapter;
    private BluetoothLeScanner scanner;
    private BluetoothGatt gatt;
    private BluetoothGattCharacteristic charSession;
    private BluetoothGattCharacteristic charScan;
    private BluetoothGattCharacteristic charConfig;
    private Cipher aes;
    private volatile boolean closed;

    public ProvisioningClient(Context context, Listener listener) {
        this.appContext = context.getApplicationContext();
        this.listener = listener;
    }

    // ------------------------------------------------------------------
    // 对外接口
    // ------------------------------------------------------------------

    /** 搜索附近的 PROV_xxx 设备（二维码扫不出来时的兜底） */
    public void scanDevices(long durationMs, DeviceScanListener cb) {
        worker.execute(() -> {
            try {
                List<Device> devices = scan(durationMs, null);
                mainHandler.post(() -> cb.onDevices(devices));
            } catch (Throwable t) {
                postError("搜索设备失败：" + message(t));
            }
        });
    }

    /**
     * 按设备名（二维码里的 name，形如 PROV_010203）连接并完成安全会话，
     * 随后让下位机扫描 WiFi，结果通过 {@link Listener#onWifiList} 返回。
     */
    public void connect(String deviceName, String pop) {
        worker.execute(() -> {
            try {
                ensureBtReady();
                postStage("正在搜索设备 " + deviceName + " …");
                List<Device> found = scan(12000, deviceName);
                if (found.isEmpty()) {
                    throw new IOException("没找到设备 " + deviceName + "，请确认下位机处于配网模式");
                }
                String address = found.get(0).address;
                postStage("正在连接设备…");
                openGatt(address);
                handshake(pop == null || pop.isEmpty() ? DEFAULT_POP : pop);
                postStage("正在扫描 WiFi…");
                List<WifiEntry> wifi = scanWifi();
                mainHandler.post(() -> listener.onWifiList(wifi));
                postStage(wifi.isEmpty() ? "没有扫描到 WiFi，可点「重新扫描 WiFi」重试"
                                        : "请选择要连接的 WiFi");
                mainHandler.post(listener::onIdle);
            } catch (Throwable t) {
                postError(message(t));
                closeGatt();
            }
        });
    }

    /** 直接按蓝牙地址连接（从「搜索附近设备」列表点进来时用） */
    public void connectByAddress(String address, String name, String pop) {
        worker.execute(() -> {
            try {
                ensureBtReady();
                postStage("正在连接 " + (name == null ? address : name) + " …");
                openGatt(address);
                handshake(pop == null || pop.isEmpty() ? DEFAULT_POP : pop);
                postStage("正在扫描 WiFi…");
                List<WifiEntry> wifi = scanWifi();
                mainHandler.post(() -> listener.onWifiList(wifi));
                postStage(wifi.isEmpty() ? "没有扫描到 WiFi，可点「重新扫描 WiFi」重试"
                                        : "请选择要连接的 WiFi");
                mainHandler.post(listener::onIdle);
            } catch (Throwable t) {
                postError(message(t));
                closeGatt();
            }
        });
    }

    /** 重新扫描 WiFi（已建立会话后调用） */
    public void rescanWifi() {
        worker.execute(() -> {
            try {
                if (charScan == null) {
                    throw new IOException("还没连接设备");
                }
                postStage("正在重新扫描 WiFi…");
                List<WifiEntry> wifi = scanWifi();
                mainHandler.post(() -> listener.onWifiList(wifi));
                postStage(wifi.isEmpty() ? "没有扫描到 WiFi" : "请选择要连接的 WiFi");
                mainHandler.post(listener::onIdle);
            } catch (Throwable t) {
                postError(message(t));
            }
        });
    }

    /** 把 SSID/密码下发给下位机并应用（即“通知下位机”） */
    public void provision(String ssid, String password) {
        worker.execute(() -> {
            try {
                if (charConfig == null || aes == null) {
                    throw new IOException("会话已断开，请重新扫码连接");
                }
                postStage("正在下发 WiFi 配置…");
                int setStatus = ProvCodec.parseConfigStatus(
                        request(charConfig, ProvCodec.setConfig(ssid, password), WRITE_TIMEOUT_MS), 13);
                if (setStatus != 0) {
                    throw new IOException("设备拒绝 WiFi 配置（status=" + setStatus + "）");
                }
                int applyStatus = ProvCodec.parseConfigStatus(
                        request(charConfig, ProvCodec.applyConfig(), WRITE_TIMEOUT_MS), 15);
                if (applyStatus != 0) {
                    throw new IOException("设备应用配置失败（status=" + applyStatus + "）");
                }
                postStage("配置已下发，正在等待设备联网…");
                pollResult(ssid);
            } catch (Throwable t) {
                postError(message(t));
            }
        });
    }

    /** 页面销毁时调用：断开连接并结束工作线程 */
    public void close() {
        closed = true;
        worker.shutdownNow();
        // 直接释放 GATT，避免工作线程还阻塞在等待回调时连接漏掉
        closeGatt();
    }

    // ------------------------------------------------------------------
    // BLE 连接与收发
    // ------------------------------------------------------------------

    private void ensureBtReady() throws IOException {
        BluetoothManager bm = (BluetoothManager) appContext.getSystemService(Context.BLUETOOTH_SERVICE);
        adapter = bm == null ? null : bm.getAdapter();
        if (adapter == null) {
            throw new IOException("本机不支持蓝牙");
        }
        if (!adapter.isEnabled()) {
            throw new IOException("请先打开手机蓝牙");
        }
        scanner = adapter.getBluetoothLeScanner();
        if (scanner == null) {
            throw new IOException("蓝牙扫描不可用");
        }
    }

    private List<Device> scan(long durationMs, String matchName) throws IOException {
        if (scanner == null) {
            ensureBtReady();
        }
        final List<Device> found = Collections.synchronizedList(new ArrayList<>());
        final CountDownLatch foundLatch = new CountDownLatch(1);
        final String target = matchName;
        final ScanCallback cb = new ScanCallback() {
            @Override
            public void onScanResult(int callbackType, ScanResult result) {
                BluetoothDevice device = result.getDevice();
                if (device == null) {
                    return;
                }
                String name = null;
                try {
                    name = device.getName();
                } catch (SecurityException ignored) {
                    // 没有蓝牙权限时退回广播里的名字
                }
                if (name == null && result.getScanRecord() != null) {
                    name = result.getScanRecord().getDeviceName();
                }
                if (name == null) {
                    return;
                }
                boolean match;
                if (target != null) {
                    match = name.equalsIgnoreCase(target);
                } else {
                    match = name.startsWith(DEVICE_NAME_PREFIX);
                }
                if (!match) {
                    return;
                }
                String address = device.getAddress();
                synchronized (found) {
                    for (Device d : found) {
                        if (d.address.equals(address)) {
                            return;
                        }
                    }
                    found.add(new Device(name, address));
                }
                if (target != null) {
                    foundLatch.countDown();
                }
            }

            @Override
            public void onScanFailed(int errorCode) {
                Log.w(TAG, "BLE scan failed: " + errorCode);
                foundLatch.countDown();
            }
        };

        ScanSettings settings = new ScanSettings.Builder()
                .setScanMode(ScanSettings.SCAN_MODE_LOW_LATENCY)
                .build();
        try {
            scanner.startScan(null, settings, cb);
        } catch (SecurityException e) {
            throw new IOException("缺少蓝牙扫描权限");
        }
        try {
            if (target != null) {
                foundLatch.await(durationMs, TimeUnit.MILLISECONDS);
            } else {
                Thread.sleep(durationMs);
            }
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            throw new IOException("已取消");
        } finally {
            try {
                scanner.stopScan(cb);
            } catch (Exception ignored) {
                // 忽略
            }
        }
        synchronized (found) {
            return new ArrayList<>(found);
        }
    }

    private final BluetoothGattCallback gattCallback = new BluetoothGattCallback() {
        @Override
        public void onConnectionStateChange(BluetoothGatt g, int status, int newState) {
            if (newState == BluetoothProfile.STATE_CONNECTED) {
                events.offer(new Ev(EV_CONNECTED, status, 0, null, null));
            } else if (newState == BluetoothProfile.STATE_DISCONNECTED) {
                events.offer(new Ev(EV_DISCONNECTED, status, 0, null, null));
            }
        }

        @Override
        public void onMtuChanged(BluetoothGatt g, int mtu, int status) {
            events.offer(new Ev(EV_MTU, status, mtu, null, null));
        }

        @Override
        public void onServicesDiscovered(BluetoothGatt g, int status) {
            events.offer(new Ev(EV_SERVICES, status, 0, null, null));
        }

        @Override
        public void onCharacteristicWrite(BluetoothGatt g, BluetoothGattCharacteristic ch, int status) {
            events.offer(new Ev(EV_WRITE, status, 0, null, null));
        }

        @Override
        public void onCharacteristicRead(BluetoothGatt g, BluetoothGattCharacteristic ch, int status) {
            byte[] value = ch.getValue() == null ? new byte[0] : ch.getValue().clone();
            events.offer(new Ev(EV_READ, status, 0, value, null));
        }
    };

    private void openGatt(String address) throws IOException {
        BluetoothDevice device;
        try {
            device = adapter.getRemoteDevice(address);
        } catch (Exception e) {
            throw new IOException("蓝牙地址无效");
        }
        events.clear();
        try {
            gatt = device.connectGatt(appContext, false, gattCallback, BluetoothDevice.TRANSPORT_LE);
        } catch (SecurityException e) {
            throw new IOException("缺少蓝牙连接权限");
        }
        if (gatt == null) {
            throw new IOException("无法发起连接");
        }
        Ev connected = await(EV_CONNECTED, 15000);
        if (connected.status != BluetoothGatt.GATT_SUCCESS) {
            throw new IOException("连接失败（status=" + connected.status + "）");
        }
        try {
            gatt.requestConnectionPriority(BluetoothGatt.CONNECTION_PRIORITY_HIGH);
        } catch (Exception ignored) {
            // 非必须
        }
        try {
            gatt.requestMtu(517);
            await(EV_MTU, 3000);
        } catch (IOException ignored) {
            // 个别机型不回调 onMtuChanged，用默认 MTU 继续
        }

        boolean requested = false;
        for (int i = 0; i < 5 && !requested; i++) {
            requested = gatt.discoverServices();
            if (!requested) {
                sleep(300);
            }
        }
        if (!requested) {
            throw new IOException("服务发现失败");
        }
        Ev svc = await(EV_SERVICES, 10000);
        if (svc.status != BluetoothGatt.GATT_SUCCESS) {
            throw new IOException("服务发现失败（status=" + svc.status + "）");
        }

        BluetoothGattService service = gatt.getService(SERVICE_UUID);
        if (service == null) {
            throw new IOException("设备不在配网模式（未找到配网服务）");
        }
        charSession = service.getCharacteristic(CHAR_SESSION);
        charScan = service.getCharacteristic(CHAR_SCAN);
        charConfig = service.getCharacteristic(CHAR_CONFIG);
        if (charSession == null || charScan == null || charConfig == null) {
            throw new IOException("配网服务特征缺失，固件版本可能不匹配");
        }
    }

    private Ev await(int type, long timeoutMs) throws IOException {
        long deadline = SystemClock.elapsedRealtime() + timeoutMs;
        while (true) {
            long remain = deadline - SystemClock.elapsedRealtime();
            if (remain <= 0) {
                throw new IOException("操作超时");
            }
            Ev e;
            try {
                e = events.poll(remain, TimeUnit.MILLISECONDS);
            } catch (InterruptedException ie) {
                Thread.currentThread().interrupt();
                throw new IOException("已取消");
            }
            if (e == null) {
                throw new IOException("操作超时");
            }
            if (e.type == EV_DISCONNECTED) {
                throw new IOException("设备已断开蓝牙");
            }
            if (e.type == type) {
                return e;
            }
        }
    }

    private byte[] transceive(BluetoothGattCharacteristic ch, byte[] data, long writeTimeoutMs)
            throws IOException {
        if (gatt == null) {
            throw new IOException("蓝牙未连接");
        }
        // 丢掉上一次残留的读写事件
        events.removeIf(e -> e.type == EV_WRITE || e.type == EV_READ);
        boolean ok;
        try {
            ok = writeCharacteristic(ch, data);
        } catch (SecurityException e) {
            throw new IOException("缺少蓝牙权限");
        }
        if (!ok) {
            throw new IOException("发送数据失败");
        }
        Ev write = await(EV_WRITE, writeTimeoutMs);
        if (write.status != BluetoothGatt.GATT_SUCCESS) {
            throw new IOException("发送数据错误（status=" + write.status + "）");
        }
        boolean readStarted;
        try {
            readStarted = gatt.readCharacteristic(ch);
        } catch (SecurityException e) {
            throw new IOException("缺少蓝牙权限");
        }
        if (!readStarted) {
            throw new IOException("读取响应失败");
        }
        Ev read = await(EV_READ, READ_TIMEOUT_MS);
        if (read.status != BluetoothGatt.GATT_SUCCESS) {
            throw new IOException("读取响应错误（status=" + read.status + "）");
        }
        return read.data;
    }

    /** 兼容 Android 13 前后两套 writeCharacteristic 重载 */
    private boolean writeCharacteristic(BluetoothGattCharacteristic ch, byte[] data) {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            // BluetoothStatusCodes.SUCCESS == 0
            return gatt.writeCharacteristic(ch, data, BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT) == 0;
        }
        ch.setWriteType(BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT);
        ch.setValue(data);
        return gatt.writeCharacteristic(ch);
    }

    // ------------------------------------------------------------------
    // 协议流程
    // ------------------------------------------------------------------

    private void handshake(String pop) throws IOException {
        postStage("正在建立加密会话…");
        byte[] privateKey = X25519.generatePrivateKey();
        byte[] publicKey = X25519.publicKey(privateKey);

        byte[] resp0Raw = transceive(charSession, ProvCodec.sessionCmd0(publicKey), WRITE_TIMEOUT_MS);
        ProvCodec.SessionResp0 resp0 = ProvCodec.parseSessionResp0(resp0Raw);
        if (resp0.status != 0) {
            throw new IOException("会话建立失败（status=" + resp0.status + "）");
        }

        byte[] shared = X25519.sharedSecret(privateKey, resp0.devicePublicKey);
        initCipher(shared, resp0.deviceRandom, pop);

        // 客户端校验数据：用密钥流前 32 字节加密设备公钥
        byte[] verify = ctr(resp0.devicePublicKey);
        byte[] resp1Raw = transceive(charSession, ProvCodec.sessionCmd1(verify), WRITE_TIMEOUT_MS);
        ProvCodec.SessionResp1 resp1 = ProvCodec.parseSessionResp1(resp1Raw);
        if (resp1.status != 0) {
            throw new IOException("安全会话校验失败（status=" + resp1.status + "）");
        }
        // 设备回的是用密钥流接下来 32 字节加密的客户端公钥
        byte[] check = ctr(resp1.deviceVerifyData);
        if (!Arrays.equals(check, publicKey)) {
            throw new IOException("设备校验失败，配网二维码里的 pop 可能不正确");
        }
    }

    private void initCipher(byte[] sharedSecret, byte[] deviceRandom, String pop) throws IOException {
        try {
            byte[] key = sharedSecret.clone();
            if (pop != null && !pop.isEmpty()) {
                byte[] popHash = MessageDigest.getInstance("SHA-256")
                        .digest(pop.getBytes(StandardCharsets.UTF_8));
                for (int i = 0; i < key.length && i < popHash.length; i++) {
                    key[i] ^= popHash[i];
                }
            }
            aes = Cipher.getInstance("AES/CTR/NoPadding");
            aes.init(Cipher.ENCRYPT_MODE,
                    new SecretKeySpec(key, "AES"),
                    new IvParameterSpec(deviceRandom));
        } catch (Exception e) {
            throw new IOException("初始化加密失败：" + e.getMessage());
        }
    }

    /** AES-CTR 加解密（CTR 对称，同一个 Cipher 连续使用即可保持密钥流位置） */
    private byte[] ctr(byte[] data) throws IOException {
        if (aes == null) {
            throw new IOException("会话尚未建立");
        }
        try {
            return aes.update(data);
        } catch (Exception e) {
            throw new IOException("加解密失败：" + e.getMessage());
        }
    }

    private byte[] request(BluetoothGattCharacteristic ch, byte[] plain, long writeTimeoutMs)
            throws IOException {
        byte[] encrypted = ctr(plain);
        byte[] response = transceive(ch, encrypted, writeTimeoutMs);
        return ctr(response);
    }

    private List<WifiEntry> scanWifi() throws IOException {
        request(charScan, ProvCodec.scanStart(false), WRITE_TIMEOUT_MS);

        int count = -1;
        List<WifiEntry> result = new ArrayList<>();
        for (int i = 0; i < 35; i++) {
            sleep(400);
            ProvCodec.ScanStatus st = ProvCodec.parseScanStatus(
                    request(charScan, ProvCodec.scanStatus(), WRITE_TIMEOUT_MS));
            if (st.finished) {
                count = st.resultCount;
                break;
            }
        }
        if (count < 0) {
            throw new IOException("WiFi 扫描超时");
        }
        for (int start = 0; start < count; start += SCAN_BATCH) {
            int n = Math.min(SCAN_BATCH, count - start);
            result.addAll(ProvCodec.parseScanResult(
                    request(charScan, ProvCodec.scanResult(start, n), WRITE_TIMEOUT_MS)));
        }
        return result;
    }

    private void pollResult(String ssid) {
        for (int i = 0; i < 30; i++) {
            sleep(1000);
            ProvCodec.StatusInfo info;
            try {
                info = ProvCodec.parseGetStatus(
                        request(charConfig, ProvCodec.getStatus(), WRITE_TIMEOUT_MS));
            } catch (IOException e) {
                // 设备拿到 IP 后会结束配网并主动断蓝牙，这通常意味着联网成功
                postStage("蓝牙已断开（设备联网后会结束配网）");
                mainHandler.post(() -> listener.onProvisioned(ssid, "", false));
                return;
            }
            if (info.staState == 0) {
                String ip = info.ip == null ? "" : info.ip;
                String name = info.ssid == null || info.ssid.isEmpty() ? ssid : info.ssid;
                postStage("配网成功，设备 IP：" + (ip.isEmpty() ? "未知" : ip));
                mainHandler.post(() -> listener.onProvisioned(name, ip, true));
                return;
            }
            if (info.staState == 3) {
                String reason = info.failReason == 0 ? "WiFi 密码错误" : "找不到该 WiFi";
                mainHandler.post(() -> listener.onProvisionFailed(reason));
                return;
            }
        }
        postStage("配置已下发，设备仍在连接，请查看设备屏幕");
        mainHandler.post(() -> listener.onProvisioned(ssid, "", false));
    }

    // ------------------------------------------------------------------

    private void closeGatt() {
        BluetoothGatt g = gatt;
        gatt = null;
        charSession = null;
        charScan = null;
        charConfig = null;
        aes = null;
        if (g != null) {
            try {
                g.disconnect();
            } catch (Exception ignored) {
                // 忽略
            }
            try {
                g.close();
            } catch (Exception ignored) {
                // 忽略
            }
        }
    }

    private void postStage(String text) {
        if (closed) {
            return;
        }
        mainHandler.post(() -> {
            if (!closed) {
                listener.onStage(text);
            }
        });
    }

    private void postError(String message) {
        if (closed) {
            return;
        }
        mainHandler.post(() -> {
            if (!closed) {
                listener.onError(message);
            }
        });
    }

    private static void sleep(long ms) {
        try {
            Thread.sleep(ms);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        }
    }

    private static String message(Throwable t) {
        if (t == null) {
            return "未知错误";
        }
        String msg = t.getMessage();
        if (msg == null || msg.isEmpty()) {
            msg = t.getClass().getSimpleName();
        }
        Log.w(TAG, "provisioning error", t);
        return msg;
    }

    /** Android 12+ 才需要 BLUETOOTH_SCAN/CONNECT，低版本用定位权限扫描 */
    public static String[] requiredPermissions() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            return new String[]{
                    android.Manifest.permission.BLUETOOTH_SCAN,
                    android.Manifest.permission.BLUETOOTH_CONNECT
            };
        }
        return new String[]{android.Manifest.permission.ACCESS_FINE_LOCATION};
    }
}

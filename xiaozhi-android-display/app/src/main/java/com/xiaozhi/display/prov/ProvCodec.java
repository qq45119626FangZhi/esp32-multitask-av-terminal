package com.xiaozhi.display.prov;

import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

/**
 * ESP-IDF 标准配网协议（protocomm + wifi_provisioning）的消息编解码。
 *
 * 对应 IDF 组件里的 proto：
 *   protocomm/proto/session.proto、sec1.proto（security1 = Curve25519 + AES-256-CTR）
 *   wifi_provisioning/proto/wifi_scan.proto、wifi_config.proto
 *
 * 这里手写 protobuf，避免引入 protobuf 运行时。字段号与 IDF 的 .proto 完全一致。
 */
final class ProvCodec {

    private ProvCodec() {
    }

    // ------------------------------------------------------------------
    // 会话建立（prov-session，security1）
    // ------------------------------------------------------------------

    /** SessionData{ sec_ver=1, sec1 = Sec1Payload{ msg=0, sc0 = SessionCmd0{ client_pubkey } } } */
    static byte[] sessionCmd0(byte[] clientPublicKey) {
        byte[] cmd0 = new Proto.Writer()
                .bytes(1, clientPublicKey)
                .toByteArray();
        byte[] sec1 = new Proto.Writer()
                .varint(1, 0)          // Sec1MsgType: Session_Command0
                .bytes(20, cmd0)       // oneof: sc0
                .toByteArray();
        return new Proto.Writer()
                .varint(2, 1)          // SessionData.sec_ver = SecScheme1
                .bytes(11, sec1)       // oneof: sec1
                .toByteArray();
    }

    /** SessionData{ sec_ver=1, sec1 = Sec1Payload{ msg=2, sc1 = SessionCmd1{ client_verify_data } } } */
    static byte[] sessionCmd1(byte[] clientVerifyData) {
        byte[] cmd1 = new Proto.Writer()
                .bytes(2, clientVerifyData)
                .toByteArray();
        byte[] sec1 = new Proto.Writer()
                .varint(1, 2)          // Sec1MsgType: Session_Command1
                .bytes(22, cmd1)       // oneof: sc1
                .toByteArray();
        return new Proto.Writer()
                .varint(2, 1)
                .bytes(11, sec1)
                .toByteArray();
    }

    static final class SessionResp0 {
        int status;
        byte[] devicePublicKey = new byte[0];
        byte[] deviceRandom = new byte[0];
    }

    static SessionResp0 parseSessionResp0(byte[] data) throws IOException {
        List<Proto.Field> root = Proto.parse(data);
        List<Proto.Field> sec1 = Proto.message(root, 11);
        if (sec1.isEmpty()) {
            throw new IOException("会话响应格式错误（缺少 sec1）");
        }
        List<Proto.Field> sr0 = Proto.message(sec1, 21);
        if (sr0.isEmpty()) {
            throw new IOException("会话响应格式错误（不是 Response0）");
        }
        SessionResp0 out = new SessionResp0();
        out.status = Proto.intValue(sr0, 1);
        out.devicePublicKey = Proto.bytesValue(sr0, 2);
        out.deviceRandom = Proto.bytesValue(sr0, 3);
        if (out.devicePublicKey.length != 32 || out.deviceRandom.length != 16) {
            throw new IOException("会话响应长度异常（pubkey=" + out.devicePublicKey.length
                    + ", random=" + out.deviceRandom.length + "）");
        }
        return out;
    }

    static final class SessionResp1 {
        int status;
        byte[] deviceVerifyData = new byte[0];
    }

    static SessionResp1 parseSessionResp1(byte[] data) throws IOException {
        List<Proto.Field> root = Proto.parse(data);
        List<Proto.Field> sec1 = Proto.message(root, 11);
        List<Proto.Field> sr1 = Proto.message(sec1, 23);
        if (sr1.isEmpty()) {
            throw new IOException("会话响应格式错误（不是 Response1）");
        }
        SessionResp1 out = new SessionResp1();
        out.status = Proto.intValue(sr1, 1);
        out.deviceVerifyData = Proto.bytesValue(sr1, 3);
        return out;
    }

    // ------------------------------------------------------------------
    // WiFi 扫描（prov-scan）
    // ------------------------------------------------------------------

    /** WiFiScanPayload{ msg=TypeCmdScanStart, cmd_scan_start{ blocking, passive, ... } } */
    static byte[] scanStart(boolean blocking) {
        byte[] cmd = new Proto.Writer()
                .varint(1, blocking ? 1 : 0)   // blocking
                .varint(2, 0)                  // passive
                .varint(3, 0)                  // group_channels
                .varint(4, 0)                  // period_ms
                .toByteArray();
        return new Proto.Writer()
                .varint(1, 0)                  // TypeCmdScanStart
                .bytes(10, cmd)
                .toByteArray();
    }

    /** WiFiScanPayload{ msg=TypeCmdScanStatus } */
    static byte[] scanStatus() {
        return new Proto.Writer()
                .varint(1, 2)                  // TypeCmdScanStatus
                .toByteArray();
    }

    /** WiFiScanPayload{ msg=TypeCmdScanResult, cmd_scan_result{ start_index, count } } */
    static byte[] scanResult(int startIndex, int count) {
        byte[] cmd = new Proto.Writer()
                .varint(1, startIndex)
                .varint(2, count)
                .toByteArray();
        return new Proto.Writer()
                .varint(1, 4)                  // TypeCmdScanResult
                .bytes(14, cmd)
                .toByteArray();
    }

    static final class ScanStatus {
        boolean finished;
        int resultCount;
    }

    static ScanStatus parseScanStatus(byte[] data) throws IOException {
        List<Proto.Field> root = Proto.parse(data);
        int status = Proto.intValue(root, 2);
        if (status != 0) {
            throw new IOException("设备扫描 WiFi 失败（status=" + status + "）");
        }
        List<Proto.Field> resp = Proto.message(root, 13);
        ScanStatus out = new ScanStatus();
        out.finished = Proto.longValue(resp, 1) != 0;
        out.resultCount = Proto.intValue(resp, 2);
        return out;
    }

    static List<WifiEntry> parseScanResult(byte[] data) throws IOException {
        List<Proto.Field> root = Proto.parse(data);
        int status = Proto.intValue(root, 2);
        if (status != 0) {
            throw new IOException("读取 WiFi 列表失败（status=" + status + "）");
        }
        List<Proto.Field> resp = Proto.message(root, 15);
        List<WifiEntry> out = new ArrayList<>();
        // 同一个 SSID 可能有多台 AP，合并成一条并保留信号最强的那台
        Map<String, WifiEntry> merged = new LinkedHashMap<>();
        for (Proto.Field entryField : Proto.findAll(resp, 1)) {
            List<Proto.Field> entry = Proto.parse(entryField.data);
            String ssid = new String(Proto.bytesValue(entry, 1), StandardCharsets.UTF_8);
            if (ssid.isEmpty()) {
                continue;
            }
            int channel = Proto.intValue(entry, 2);
            int rssi = Proto.intValue(entry, 3);
            int auth = Proto.intValue(entry, 5);
            WifiEntry old = merged.get(ssid);
            if (old == null || rssi > old.getRssi()) {
                merged.put(ssid, new WifiEntry(ssid, rssi, auth, channel));
            }
        }
        out.addAll(merged.values());
        return out;
    }

    // ------------------------------------------------------------------
    // WiFi 配置（prov-config）
    // ------------------------------------------------------------------

    /** WiFiConfigPayload{ msg=TypeCmdSetConfig, cmd_set_config{ ssid, passphrase } } */
    static byte[] setConfig(String ssid, String password) {
        byte[] cmd = new Proto.Writer()
                .bytes(1, ssid.getBytes(StandardCharsets.UTF_8))
                .bytes(2, password == null ? new byte[0] : password.getBytes(StandardCharsets.UTF_8))
                .toByteArray();
        return new Proto.Writer()
                .varint(1, 2)                  // TypeCmdSetConfig
                .bytes(12, cmd)
                .toByteArray();
    }

    /** WiFiConfigPayload{ msg=TypeCmdApplyConfig } */
    static byte[] applyConfig() {
        return new Proto.Writer()
                .varint(1, 4)                  // TypeCmdApplyConfig
                .bytes(14, new byte[0])
                .toByteArray();
    }

    /** WiFiConfigPayload{ msg=TypeCmdGetStatus } */
    static byte[] getStatus() {
        return new Proto.Writer()
                .varint(1, 0)                  // TypeCmdGetStatus
                .bytes(10, new byte[0])
                .toByteArray();
    }

    /** 解析 RespSetConfig / RespApplyConfig 里的 status（0 = Success） */
    static int parseConfigStatus(byte[] data, int responseField) throws IOException {
        List<Proto.Field> root = Proto.parse(data);
        List<Proto.Field> resp = Proto.message(root, responseField);
        if (resp.isEmpty()) {
            // 设备直接返回失败时，状态在 WiFiConfigPayload.status（字段 2）
            return Proto.intValue(root, 2);
        }
        return Proto.intValue(resp, 1);
    }

    static final class StatusInfo {
        /** WifiStationState：0 已连接 / 1 连接中 / 2 已断开 / 3 连接失败 */
        int staState;
        /** WifiConnectFailedReason：0 密码错误 / 1 找不到网络 */
        int failReason;
        String ip = "";
        String ssid = "";
    }

    static StatusInfo parseGetStatus(byte[] data) throws IOException {
        List<Proto.Field> root = Proto.parse(data);
        List<Proto.Field> resp = Proto.message(root, 11);
        int status = Proto.intValue(resp, 1);
        if (status != 0) {
            throw new IOException("读取联网状态失败（status=" + status + "）");
        }
        StatusInfo out = new StatusInfo();
        out.staState = Proto.intValue(resp, 2);
        out.failReason = Proto.intValue(resp, 10);
        List<Proto.Field> connected = Proto.message(resp, 11);
        out.ip = Proto.stringValue(connected, 1);
        out.ssid = new String(Proto.bytesValue(connected, 3), StandardCharsets.UTF_8);
        return out;
    }
}

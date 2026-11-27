package com.xiaozhi.display.prov;

/**
 * 下位机扫描到的一个 WiFi（由 prov-scan 返回）。
 * auth 取 ESP-IDF wifi_auth_mode_t 的枚举值，0 表示开放网络。
 */
public class WifiEntry {

    private final String ssid;
    private final int rssi;
    private final int auth;
    private final int channel;

    WifiEntry(String ssid, int rssi, int auth, int channel) {
        this.ssid = ssid;
        this.rssi = rssi;
        this.auth = auth;
        this.channel = channel;
    }

    public String getSsid() {
        return ssid;
    }

    public int getRssi() {
        return rssi;
    }

    public int getAuth() {
        return auth;
    }

    public int getChannel() {
        return channel;
    }

    public boolean isOpen() {
        return auth == 0;
    }

    /** 0..4 格信号，界面用来画强度 */
    public int getSignalLevel() {
        if (rssi >= -55) {
            return 4;
        }
        if (rssi >= -67) {
            return 3;
        }
        if (rssi >= -78) {
            return 2;
        }
        if (rssi >= -88) {
            return 1;
        }
        return 0;
    }

    public String getAuthText() {
        switch (auth) {
            case 0:
                return "开放";
            case 1:
                return "WEP";
            case 2:
                return "WPA";
            case 3:
                return "WPA2";
            case 4:
                return "WPA/WPA2";
            case 5:
                return "WPA2 企业";
            case 6:
                return "WPA3";
            case 7:
                return "WPA2/WPA3";
            default:
                return "加密";
        }
    }
}

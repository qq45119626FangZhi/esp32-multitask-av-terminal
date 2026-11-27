package com.xiaozhi.display.prov;

import org.json.JSONObject;

import java.net.URLDecoder;
import java.util.Locale;

/**
 * 下位机屏幕上显示的配网二维码内容，固件里由 wifi_prov_print_qr() 生成：
 *
 *   {"ver":"v1","name":"PROV_010203","pop":"abcd1234","transport":"ble"}
 *
 * 同时兼容纯文本 / URL 形式，方便以后换二维码格式。
 */
public final class ProvQrPayload {

    /** 固件里写死的缺省 PoP */
    public static final String DEFAULT_POP = "abcd1234";

    public final String name;
    public final String pop;

    private ProvQrPayload(String name, String pop) {
        this.name = name;
        this.pop = pop;
    }

    /** 解析失败返回 null */
    public static ProvQrPayload parse(String text) {
        if (text == null) {
            return null;
        }
        String raw = text.trim();
        if (raw.isEmpty()) {
            return null;
        }

        // 1) 固件标准 JSON
        if (raw.startsWith("{")) {
            try {
                JSONObject o = new JSONObject(raw);
                String name = o.optString("name", "").trim();
                if (!name.isEmpty()) {
                    String pop = o.optString("pop", "").trim();
                    return new ProvQrPayload(name, pop.isEmpty() ? DEFAULT_POP : pop);
                }
            } catch (Exception ignored) {
                // 继续尝试其它格式
            }
        }

        // 2) URL 形式：xiaozhi://prov?name=PROV_010203&pop=abcd1234
        if (raw.toLowerCase(Locale.US).startsWith("xiaozhi://")
                || raw.toLowerCase(Locale.US).startsWith("prov://")) {
            String query = raw.contains("?") ? raw.substring(raw.indexOf('?') + 1) : "";
            String name = null;
            String pop = null;
            for (String pair : query.split("&")) {
                int eq = pair.indexOf('=');
                if (eq <= 0) {
                    continue;
                }
                String key = pair.substring(0, eq);
                String value = pair.substring(eq + 1);
                if ("name".equals(key)) {
                    name = value;
                } else if ("pop".equals(key)) {
                    pop = value;
                }
            }
            if (name != null && !name.isEmpty()) {
                return new ProvQrPayload(name.trim(), pop == null || pop.isEmpty() ? DEFAULT_POP : pop);
            }
        }

        // 3) 纯文本：PROV_010203
        try {
            String decoded = URLDecoder.decode(raw, "UTF-8");
            if (decoded.matches("(?i)PROV_[0-9A-Z]{4,}")) {
                return new ProvQrPayload(decoded.toUpperCase(Locale.US), DEFAULT_POP);
            }
        } catch (Exception ignored) {
            // 忽略
        }
        return null;
    }
}

package com.xiaozhi.display.ui;

import android.view.LayoutInflater;
import android.view.ViewGroup;

import androidx.annotation.NonNull;
import androidx.recyclerview.widget.RecyclerView;

import com.xiaozhi.display.R;
import com.xiaozhi.display.databinding.ItemWifiBinding;
import com.xiaozhi.display.prov.WifiEntry;

import java.util.ArrayList;
import java.util.List;
import java.util.Locale;

/** 配网页的 WiFi 列表：SSID + 加密方式/信号强度。 */
public class WifiListAdapter extends RecyclerView.Adapter<WifiListAdapter.Holder> {

    public interface OnWifiClick {
        void onClick(WifiEntry entry);
    }

    private static final String[] BARS = {"▁", "▂▄", "▂▄▆", "▂▄▆█"};

    private final List<WifiEntry> items = new ArrayList<>();
    private final OnWifiClick listener;

    public WifiListAdapter(OnWifiClick listener) {
        this.listener = listener;
    }

    public void submit(List<WifiEntry> list) {
        items.clear();
        if (list != null) {
            items.addAll(list);
        }
        notifyDataSetChanged();
    }

    @NonNull
    @Override
    public Holder onCreateViewHolder(@NonNull ViewGroup parent, int viewType) {
        ItemWifiBinding binding = ItemWifiBinding.inflate(
                LayoutInflater.from(parent.getContext()), parent, false);
        return new Holder(binding);
    }

    @Override
    public void onBindViewHolder(@NonNull Holder holder, int position) {
        WifiEntry entry = items.get(position);
        holder.binding.tvSsid.setText(entry.getSsid());
        holder.binding.tvSub.setText(String.format(Locale.US, "%s · %d dBm",
                entry.getAuthText(), entry.getRssi()));
        int level = Math.max(0, Math.min(BARS.length - 1, entry.getSignalLevel() - 1));
        holder.binding.tvSignal.setText(BARS[level]);
        holder.binding.tvSignal.setTextColor(holder.binding.getRoot().getContext().getColor(
                entry.getSignalLevel() >= 2 ? R.color.accent : R.color.textSub));
        holder.binding.getRoot().setOnClickListener(v -> listener.onClick(entry));
    }

    @Override
    public int getItemCount() {
        return items.size();
    }

    static class Holder extends RecyclerView.ViewHolder {
        final ItemWifiBinding binding;

        Holder(ItemWifiBinding binding) {
            super(binding.getRoot());
            this.binding = binding;
        }
    }
}

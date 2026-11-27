package com.xiaozhi.display.ui;

import android.Manifest;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.graphics.ImageFormat;
import android.graphics.Matrix;
import android.graphics.RectF;
import android.graphics.SurfaceTexture;
import android.hardware.camera2.CameraAccessException;
import android.hardware.camera2.CameraCaptureSession;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CameraDevice;
import android.hardware.camera2.CameraManager;
import android.hardware.camera2.CameraMetadata;
import android.hardware.camera2.CaptureRequest;
import android.hardware.camera2.params.StreamConfigurationMap;
import android.media.Image;
import android.media.ImageReader;
import android.os.Bundle;
import android.os.Handler;
import android.os.HandlerThread;
import android.util.Log;
import android.util.Size;
import android.view.Surface;
import android.view.TextureView;
import android.widget.Toast;

import androidx.annotation.NonNull;
import androidx.appcompat.app.AppCompatActivity;
import androidx.core.app.ActivityCompat;
import androidx.core.content.ContextCompat;

import com.google.zxing.BarcodeFormat;
import com.google.zxing.BinaryBitmap;
import com.google.zxing.DecodeHintType;
import com.google.zxing.MultiFormatReader;
import com.google.zxing.NotFoundException;
import com.google.zxing.PlanarYUVLuminanceSource;
import com.google.zxing.Result;
import com.google.zxing.common.HybridBinarizer;
import com.xiaozhi.display.R;
import com.xiaozhi.display.databinding.ActivityQrScanBinding;

import java.nio.ByteBuffer;
import java.util.ArrayList;
import java.util.EnumMap;
import java.util.EnumSet;
import java.util.List;
import java.util.Map;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.atomic.AtomicBoolean;

/**
 * 二维码扫描页：Camera2 预览 + ZXing 解码。
 * 只用于扫描下位机屏幕上显示的配网二维码，扫到即返回文本。
 */
public class QrScanActivity extends AppCompatActivity {

    public static final String EXTRA_QR_TEXT = "qr_text";

    private static final String TAG = "QrScanActivity";
    private static final int REQ_CAMERA = 3001;
    /** 两帧之间至少间隔这么久，避免占满 CPU */
    private static final long DECODE_INTERVAL_MS = 120L;

    private ActivityQrScanBinding binding;

    private HandlerThread bgThread;
    private Handler bgHandler;
    private ExecutorService decodeExecutor;
    private final AtomicBoolean decoding = new AtomicBoolean(false);

    private CameraDevice cameraDevice;
    private CameraCaptureSession captureSession;
    private ImageReader imageReader;
    private CaptureRequest.Builder previewRequest;
    private String cameraId;
    private Size captureSize;
    private int sensorOrientation;
    private MultiFormatReader reader;
    private long lastDecodeAt;
    private volatile boolean finished;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        binding = ActivityQrScanBinding.inflate(getLayoutInflater());
        setContentView(binding.getRoot());

        initReader();

        bgThread = new HandlerThread("qr-camera");
        bgThread.start();
        bgHandler = new Handler(bgThread.getLooper());
        decodeExecutor = Executors.newSingleThreadExecutor();

        binding.btnCancel.setOnClickListener(v -> finish());
        binding.preview.setSurfaceTextureListener(surfaceListener);

        if (ContextCompat.checkSelfPermission(this, Manifest.permission.CAMERA)
                != PackageManager.PERMISSION_GRANTED) {
            ActivityCompat.requestPermissions(this,
                    new String[]{Manifest.permission.CAMERA}, REQ_CAMERA);
        } else {
            startPreviewIfReady();
        }
    }

    private void initReader() {
        reader = new MultiFormatReader();
        Map<DecodeHintType, Object> hints = new EnumMap<>(DecodeHintType.class);
        hints.put(DecodeHintType.POSSIBLE_FORMATS, EnumSet.of(BarcodeFormat.QR_CODE));
        hints.put(DecodeHintType.TRY_HARDER, Boolean.TRUE);
        hints.put(DecodeHintType.CHARACTER_SET, "UTF-8");
        reader.setHints(hints);
    }

    private final TextureView.SurfaceTextureListener surfaceListener =
            new TextureView.SurfaceTextureListener() {
                @Override
                public void onSurfaceTextureAvailable(@NonNull SurfaceTexture surface, int width, int height) {
                    startPreviewIfReady();
                }

                @Override
                public void onSurfaceTextureSizeChanged(@NonNull SurfaceTexture surface, int width, int height) {
                    // 忽略：预览尺寸固定
                }

                @Override
                public boolean onSurfaceTextureDestroyed(@NonNull SurfaceTexture surface) {
                    closeCamera();
                    return true;
                }

                @Override
                public void onSurfaceTextureUpdated(@NonNull SurfaceTexture surface) {
                    // 忽略
                }
            };

    private void startPreviewIfReady() {
        if (!binding.preview.isAvailable() || finished) {
            return;
        }
        if (ContextCompat.checkSelfPermission(this, Manifest.permission.CAMERA)
                != PackageManager.PERMISSION_GRANTED) {
            return;
        }
        openCamera();
    }

    @Override
    public void onRequestPermissionsResult(int requestCode, @NonNull String[] permissions,
                                           @NonNull int[] grantResults) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults);
        if (requestCode != REQ_CAMERA) {
            return;
        }
        if (grantResults.length > 0 && grantResults[0] == PackageManager.PERMISSION_GRANTED) {
            startPreviewIfReady();
        } else {
            Toast.makeText(this, R.string.qr_camera_denied, Toast.LENGTH_SHORT).show();
            finish();
        }
    }

    private void openCamera() {
        if (cameraDevice != null) {
            return;
        }
        CameraManager manager = (CameraManager) getSystemService(CAMERA_SERVICE);
        if (manager == null) {
            Toast.makeText(this, R.string.qr_camera_unavailable, Toast.LENGTH_SHORT).show();
            finish();
            return;
        }
        try {
            cameraId = findBackCamera(manager);
            if (cameraId == null) {
                Toast.makeText(this, R.string.qr_camera_unavailable, Toast.LENGTH_SHORT).show();
                finish();
                return;
            }
            CameraCharacteristics characteristics = manager.getCameraCharacteristics(cameraId);
            Integer orientation = characteristics.get(CameraCharacteristics.SENSOR_ORIENTATION);
            sensorOrientation = orientation == null ? 90 : orientation;
            StreamConfigurationMap map =
                    characteristics.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP);
            captureSize = chooseSize(map == null ? null
                    : map.getOutputSizes(ImageFormat.YUV_420_888));
            if (captureSize == null) {
                Toast.makeText(this, R.string.qr_camera_unavailable, Toast.LENGTH_SHORT).show();
                finish();
                return;
            }
            binding.preview.getSurfaceTexture().setDefaultBufferSize(
                    captureSize.getWidth(), captureSize.getHeight());
            manager.openCamera(cameraId, deviceCallback, bgHandler);
        } catch (SecurityException e) {
            Toast.makeText(this, R.string.qr_camera_denied, Toast.LENGTH_SHORT).show();
            finish();
        } catch (CameraAccessException | IllegalArgumentException e) {
            Log.w(TAG, "openCamera failed", e);
            Toast.makeText(this, R.string.qr_camera_unavailable, Toast.LENGTH_SHORT).show();
            finish();
        }
    }

    private String findBackCamera(CameraManager manager) throws CameraAccessException {
        String fallback = null;
        for (String id : manager.getCameraIdList()) {
            CameraCharacteristics c = manager.getCameraCharacteristics(id);
            Integer facing = c.get(CameraCharacteristics.LENS_FACING);
            if (facing != null && facing == CameraMetadata.LENS_FACING_BACK) {
                return id;
            }
            if (fallback == null) {
                fallback = id;
            }
        }
        return fallback;
    }

    /** 选 1280x720 附近、面积不超过它的最大尺寸，兼顾识别率与解码耗时 */
    private Size chooseSize(Size[] sizes) {
        if (sizes == null || sizes.length == 0) {
            return null;
        }
        Size best = null;
        for (Size s : sizes) {
            long pixels = (long) s.getWidth() * s.getHeight();
            if (pixels > 1280L * 720L) {
                continue;
            }
            if (best == null || pixels > (long) best.getWidth() * best.getHeight()) {
                best = s;
            }
        }
        return best != null ? best : sizes[0];
    }

    private final CameraDevice.StateCallback deviceCallback = new CameraDevice.StateCallback() {
        @Override
        public void onOpened(@NonNull CameraDevice camera) {
            cameraDevice = camera;
            createSession();
        }

        @Override
        public void onDisconnected(@NonNull CameraDevice camera) {
            camera.close();
            cameraDevice = null;
        }

        @Override
        public void onError(@NonNull CameraDevice camera, int error) {
            Log.w(TAG, "camera error " + error);
            camera.close();
            cameraDevice = null;
            runOnUiThread(() -> {
                Toast.makeText(QrScanActivity.this, R.string.qr_camera_unavailable,
                        Toast.LENGTH_SHORT).show();
                finish();
            });
        }
    };

    private void createSession() {
        try {
            imageReader = ImageReader.newInstance(
                    captureSize.getWidth(), captureSize.getHeight(), ImageFormat.YUV_420_888, 2);
            imageReader.setOnImageAvailableListener(this::onImageAvailable, bgHandler);

            SurfaceTexture texture = binding.preview.getSurfaceTexture();
            if (texture == null) {
                return;
            }
            texture.setDefaultBufferSize(captureSize.getWidth(), captureSize.getHeight());
            applyPreviewTransform();
            Surface previewSurface = new Surface(texture);
            List<Surface> surfaces = new ArrayList<>();
            surfaces.add(previewSurface);
            surfaces.add(imageReader.getSurface());

            previewRequest = cameraDevice.createCaptureRequest(CameraDevice.TEMPLATE_PREVIEW);
            previewRequest.addTarget(previewSurface);
            previewRequest.addTarget(imageReader.getSurface());
            previewRequest.set(CaptureRequest.CONTROL_AF_MODE,
                    CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_PICTURE);

            cameraDevice.createCaptureSession(surfaces, new CameraCaptureSession.StateCallback() {
                @Override
                public void onConfigured(@NonNull CameraCaptureSession session) {
                    if (cameraDevice == null) {
                        return;
                    }
                    captureSession = session;
                    try {
                        session.setRepeatingRequest(previewRequest.build(), null, bgHandler);
                    } catch (CameraAccessException | IllegalStateException e) {
                        Log.w(TAG, "setRepeatingRequest failed", e);
                    }
                }

                @Override
                public void onConfigureFailed(@NonNull CameraCaptureSession session) {
                    runOnUiThread(() -> {
                        Toast.makeText(QrScanActivity.this, R.string.qr_camera_unavailable,
                                Toast.LENGTH_SHORT).show();
                        finish();
                    });
                }
            }, bgHandler);
        } catch (CameraAccessException | IllegalStateException e) {
            Log.w(TAG, "createSession failed", e);
        }
    }

    /** 竖屏下把相机画面旋转/铺满，避免预览被拉伸或躺倒（识别用的是原始帧，不受影响） */
    private void applyPreviewTransform() {
        int viewW = binding.preview.getWidth();
        int viewH = binding.preview.getHeight();
        if (viewW == 0 || viewH == 0 || captureSize == null) {
            return;
        }
        RectF viewRect = new RectF(0, 0, viewW, viewH);
        RectF bufferRect = new RectF(0, 0, captureSize.getHeight(), captureSize.getWidth());
        bufferRect.offset(viewRect.centerX() - bufferRect.centerX(),
                viewRect.centerY() - bufferRect.centerY());

        Matrix matrix = new Matrix();
        matrix.setRectToRect(viewRect, bufferRect, Matrix.ScaleToFit.FILL);
        float scale = Math.max((float) viewH / captureSize.getHeight(),
                (float) viewW / captureSize.getWidth());
        matrix.postScale(scale, scale, viewRect.centerX(), viewRect.centerY());
        matrix.postRotate(sensorOrientation, viewRect.centerX(), viewRect.centerY());
        binding.preview.setTransform(matrix);
    }

    private void onImageAvailable(ImageReader ir) {
        Image image = null;
        try {
            image = ir.acquireLatestImage();
        } catch (Exception e) {
            return;
        }
        if (image == null) {
            return;
        }
        long now = System.currentTimeMillis();
        if (finished || now - lastDecodeAt < DECODE_INTERVAL_MS || !decoding.compareAndSet(false, true)) {
            image.close();
            return;
        }
        lastDecodeAt = now;

        final int width = image.getWidth();
        final int height = image.getHeight();
        final byte[] luminance;
        try {
            luminance = extractLuminance(image);
        } catch (Exception e) {
            image.close();
            decoding.set(false);
            return;
        }
        image.close();

        decodeExecutor.execute(() -> {
            try {
                decodeFrame(luminance, width, height);
            } finally {
                decoding.set(false);
            }
        });
    }

    /** 取 Y 平面（灰度）数据，按 rowStride/pixelStride 整理成紧凑数组 */
    private byte[] extractLuminance(Image image) {
        Image.Plane plane = image.getPlanes()[0];
        ByteBuffer buffer = plane.getBuffer();
        int width = image.getWidth();
        int height = image.getHeight();
        int rowStride = plane.getRowStride();
        int pixelStride = plane.getPixelStride();

        byte[] out = new byte[width * height];
        if (pixelStride == 1) {
            // 常见情况：Y 平面 pixelStride=1，按行批量拷贝（比逐像素快很多）
            ByteBuffer dup = buffer.duplicate();
            for (int y = 0; y < height; y++) {
                int rowStart = y * rowStride;
                int copyLen = Math.min(width, Math.max(0, buffer.limit() - rowStart));
                if (copyLen <= 0) {
                    break;
                }
                dup.position(rowStart);
                dup.get(out, y * width, copyLen);
            }
        } else {
            int offset = 0;
            for (int y = 0; y < height; y++) {
                int rowStart = y * rowStride;
                for (int x = 0; x < width; x++) {
                    int idx = rowStart + x * pixelStride;
                    out[offset++] = idx < buffer.limit() ? buffer.get(idx) : 0;
                }
            }
        }
        return out;
    }

    private void decodeFrame(byte[] luminance, int width, int height) {
        try {
            PlanarYUVLuminanceSource source =
                    new PlanarYUVLuminanceSource(luminance, width, height, 0, 0, width, height, false);
            BinaryBitmap bitmap = new BinaryBitmap(new HybridBinarizer(source));
            Result result = reader.decodeWithState(bitmap);
            if (result != null && result.getText() != null) {
                onQrFound(result.getText());
            }
        } catch (NotFoundException ignored) {
            // 这一帧没识别到，继续下一帧
        } catch (Exception e) {
            Log.w(TAG, "decode failed", e);
        }
    }

    private void onQrFound(String text) {
        if (finished) {
            return;
        }
        finished = true;
        runOnUiThread(() -> {
            Intent data = new Intent();
            data.putExtra(EXTRA_QR_TEXT, text);
            setResult(RESULT_OK, data);
            finish();
        });
    }

    private void closeCamera() {
        if (captureSession != null) {
            try {
                captureSession.close();
            } catch (Exception ignored) {
                // 忽略
            }
            captureSession = null;
        }
        if (cameraDevice != null) {
            try {
                cameraDevice.close();
            } catch (Exception ignored) {
                // 忽略
            }
            cameraDevice = null;
        }
        if (imageReader != null) {
            try {
                imageReader.close();
            } catch (Exception ignored) {
                // 忽略
            }
            imageReader = null;
        }
    }

    @Override
    protected void onStart() {
        super.onStart();
        // 从后台回来时 Surface 可能早已就绪，需要主动重开相机
        startPreviewIfReady();
    }

    @Override
    protected void onStop() {
        closeCamera();
        super.onStop();
    }

    @Override
    protected void onDestroy() {
        finished = true;
        closeCamera();
        if (decodeExecutor != null) {
            decodeExecutor.shutdownNow();
        }
        if (bgThread != null) {
            bgThread.quitSafely();
        }
        super.onDestroy();
    }
}

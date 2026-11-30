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
 * 二维码扫描页：Camera2 预览（TextureView）+ ZXing 解码。
 *
 * 预览变换采用 Camera2 官方示例的写法（setRectToRect + 等比 postScale），
 * 只额外叠加一个旋转角，保证画面等比、不变形。
 */
public class QrScanActivity extends AppCompatActivity {

    public static final String EXTRA_QR_TEXT = "qr_text";

    private static final String TAG = "QrScanActivity";
    private static final int REQ_CAMERA = 3001;
    /** 两帧之间至少间隔这么久，避免占满 CPU */
    private static final long DECODE_INTERVAL_MS = 120L;
    /**
     * 预览额外校正角度：实际画面比标准方向多转了 90°，这里回退 -90°。
     * 换设备后角度不对，只改这一个值即可（0 / -90 / 90 / 180）。
     */
    private static final int PREVIEW_ROTATION_OFFSET = -90;

    private ActivityQrScanBinding binding;

    private HandlerThread bgThread;
    private Handler bgHandler;
    private ExecutorService decodeExecutor;
    private final AtomicBoolean decoding = new AtomicBoolean(false);

    private CameraDevice cameraDevice;
    private boolean cameraOpening;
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
                    applyPreviewTransform();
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
    protected void onStart() {
        super.onStart();
        startPreviewIfReady();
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

    // ------------------------------------------------------------------
    // 相机
    // ------------------------------------------------------------------

    private void openCamera() {
        if (cameraDevice != null || cameraOpening) {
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
            SurfaceTexture texture = binding.preview.getSurfaceTexture();
            if (texture != null) {
                texture.setDefaultBufferSize(captureSize.getWidth(), captureSize.getHeight());
            }
            cameraOpening = true;
            manager.openCamera(cameraId, deviceCallback, bgHandler);
        } catch (SecurityException e) {
            cameraOpening = false;
            Toast.makeText(this, R.string.qr_camera_denied, Toast.LENGTH_SHORT).show();
            finish();
        } catch (CameraAccessException | IllegalArgumentException e) {
            cameraOpening = false;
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

    /** 选 1280x720 附近、面积不超过它的最大尺寸，兼顾清晰度与解码耗时 */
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
            cameraOpening = false;
            cameraDevice = camera;
            createSession();
        }

        @Override
        public void onDisconnected(@NonNull CameraDevice camera) {
            cameraOpening = false;
            camera.close();
            cameraDevice = null;
        }

        @Override
        public void onError(@NonNull CameraDevice camera, int error) {
            Log.w(TAG, "camera error " + error);
            cameraOpening = false;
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
            if (texture == null || cameraDevice == null) {
                return;
            }
            texture.setDefaultBufferSize(captureSize.getWidth(), captureSize.getHeight());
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
                    // 会话配置好后再设置预览变换，避免视图尺寸尚未确定
                    runOnUiThread(QrScanActivity.this::applyPreviewTransform);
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

    /**
     * 预览变换：Camera2 官方示例的等比铺满写法。
     * setRectToRect 先把 view 映射到“宽高互换”的 buffer 矩形，
     * 再用统一的 scale 放大铺满，最后按 sensor 角度旋转——全程只有一个缩放系数，
     * 所以画面不会被横向拉伸。
     */
    private void applyPreviewTransform() {
        int viewW = binding.preview.getWidth();
        int viewH = binding.preview.getHeight();
        if (viewW == 0 || viewH == 0 || captureSize == null) {
            return;
        }

        float centerX = viewW / 2f;
        float centerY = viewH / 2f;
        RectF viewRect = new RectF(0, 0, viewW, viewH);
        RectF bufferRect = new RectF(0, 0, captureSize.getHeight(), captureSize.getWidth());
        bufferRect.offset(centerX - bufferRect.centerX(), centerY - bufferRect.centerY());

        Matrix matrix = new Matrix();
        matrix.setRectToRect(viewRect, bufferRect, Matrix.ScaleToFit.FILL);
        float scale = Math.max((float) viewH / captureSize.getHeight(),
                (float) viewW / captureSize.getWidth());
        matrix.postScale(scale, scale, centerX, centerY);

        int rotation = ((sensorOrientation + PREVIEW_ROTATION_OFFSET) % 360 + 360) % 360;
        matrix.postRotate(rotation, centerX, centerY);
        binding.preview.setTransform(matrix);
    }

    // ------------------------------------------------------------------
    // 二维码解码
    // ------------------------------------------------------------------

    private void onImageAvailable(ImageReader ir) {
        Image image;
        try {
            image = ir.acquireLatestImage();
        } catch (Exception e) {
            return;
        }
        if (image == null) {
            return;
        }
        long now = System.currentTimeMillis();
        if (finished || now - lastDecodeAt < DECODE_INTERVAL_MS
                || !decoding.compareAndSet(false, true)) {
            image.close();
            return;
        }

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
        lastDecodeAt = now;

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
        if (finished) {
            return;
        }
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

    // ------------------------------------------------------------------

    private void closeCamera() {
        cameraOpening = false;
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

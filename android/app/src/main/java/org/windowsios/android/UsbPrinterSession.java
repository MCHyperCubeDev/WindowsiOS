package org.windowsios.android;

import android.app.PendingIntent;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.hardware.usb.UsbConstants;
import android.hardware.usb.UsbDevice;
import android.hardware.usb.UsbDeviceConnection;
import android.hardware.usb.UsbEndpoint;
import android.hardware.usb.UsbInterface;
import android.hardware.usb.UsbManager;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;

import java.nio.charset.StandardCharsets;
import java.util.Arrays;
import java.util.Locale;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicLong;

final class UsbPrinterSession {
    private static final String TAG = "WindowsARM64";
    private static final String ACTION_USB_PERMISSION = "org.windowsios.android.USB_PERMISSION";
    private static final int READ_SIZE = 16 * 1024;
    private static final int READ_TIMEOUT_MS = 250;

    private final Context context;
    private final UsbManager manager;
    private final Handler handler = new Handler(Looper.getMainLooper());
    private volatile String status = "未检测到 USB 打印机";
    private volatile UsbDeviceConnection connection;
    private volatile boolean attached;
    private volatile boolean reading;
    private volatile String transferError = "";
    private volatile String deviceIdSource = "";
    private final AtomicInteger controlCalls = new AtomicInteger();
    private final AtomicInteger controlFailures = new AtomicInteger();
    private final AtomicInteger bulkOutCalls = new AtomicInteger();
    private final AtomicInteger bulkOutFailures = new AtomicInteger();
    private final AtomicLong bulkOutBytes = new AtomicLong();
    private volatile UsbDevice selectedDevice;
    private volatile UsbInterface selectedInterface;
    private volatile UsbEndpoint bulkIn;
    private volatile UsbEndpoint bulkOut;
    private Thread reader;
    private long generation;
    private boolean registered;
    private boolean closed;
    private String permissionDeniedFor;
    private String permissionRequestedFor;

    private final Runnable attachRetry = new Runnable() {
        @Override public void run() {
            if (!closed && connection != null && !attached) tryNativeAttach();
        }
    };

    private final BroadcastReceiver receiver = new BroadcastReceiver() {
        @Override public void onReceive(Context source, Intent intent) {
            String action = intent.getAction();
            if (ACTION_USB_PERMISSION.equals(action)) {
                UsbDevice device = parcelableDevice(intent);
                if (device == null) {
                    permissionRequestedFor = null;
                    refresh(false);
                    return;
                }
                if (intent.getBooleanExtra(UsbManager.EXTRA_PERMISSION_GRANTED, false)) {
                    permissionDeniedFor = null;
                    permissionRequestedFor = null;
                    open(device);
                } else {
                    permissionRequestedFor = null;
                    permissionDeniedFor = deviceKey(device);
                    status = "USB 打印机权限被拒绝。点“重新扫描”可再次授权。";
                }
            } else if (UsbManager.ACTION_USB_DEVICE_ATTACHED.equals(action)) {
                UsbDevice device = parcelableDevice(intent);
                status = device != null && printerInterface(device) != null ?
                    "检测到 USB 打印机，正在申请访问权限…" : status;
                handler.post(() -> refresh(false));
            } else if (UsbManager.ACTION_USB_DEVICE_DETACHED.equals(action)) {
                UsbDevice device = parcelableDevice(intent);
                if (device != null && selectedDevice != null &&
                    device.getDeviceId() == selectedDevice.getDeviceId()) {
                    closeDevice(false);
                    status = "USB 打印机已拔出";
                }
                handler.post(() -> refresh(false));
            }
        }
    };

    UsbPrinterSession(Context context) {
        this.context = context.getApplicationContext();
        manager = (UsbManager)context.getSystemService(Context.USB_SERVICE);
    }

    void start() {
        if (registered || closed || manager == null) return;
        IntentFilter filter = new IntentFilter();
        filter.addAction(ACTION_USB_PERMISSION);
        filter.addAction(UsbManager.ACTION_USB_DEVICE_ATTACHED);
        filter.addAction(UsbManager.ACTION_USB_DEVICE_DETACHED);
        if (Build.VERSION.SDK_INT >= 33)
            context.registerReceiver(receiver, filter, Context.RECEIVER_EXPORTED);
        else
            context.registerReceiver(receiver, filter);
        registered = true;
        refresh(false);
    }

    String status() {
        if (!attached || bulkIn == null || bulkOut == null) return status;
        StringBuilder details = new StringBuilder(status);
        UsbInterface printer = selectedInterface;
        if (printer != null)
            details.append("\n接口：").append(printer.getId())
                .append("，备用设置：").append(printer.getAlternateSetting())
                .append("，协议：").append(printer.getInterfaceProtocol());
        details.append("\n\n端点：IN ")
            .append(String.format(Locale.US, "0x%02X/%d B",
                bulkIn.getAddress(), bulkIn.getMaxPacketSize()))
            .append("，OUT ")
            .append(String.format(Locale.US, "0x%02X/%d B",
                bulkOut.getAddress(), bulkOut.getMaxPacketSize()))
            .append("\n打印数据：OUT ")
            .append(bulkOutCalls.get())
            .append(" 次，")
            .append(bulkOutBytes.get())
            .append(" 字节，失败 ")
            .append(bulkOutFailures.get())
            .append(" 次");
        details.append("\n控制请求：")
            .append(controlCalls.get())
            .append(" 次，失败 ")
            .append(controlFailures.get())
            .append(" 次");
        if (!deviceIdSource.isEmpty())
            details.append("\nIEEE 1284 ID：").append(deviceIdSource);
        if (!transferError.isEmpty()) details.append("\n最近错误：").append(transferError);
        return details.toString();
    }

    void refresh(boolean requestAgain) {
        if (closed || manager == null) return;
        if (requestAgain) {
            permissionDeniedFor = null;
            permissionRequestedFor = null;
        }
        UsbDevice active = selectedDevice;
        if (active != null && connection != null) {
            if (attached) {
                status = attachedStatus(active);
                return;
            }
            if (manager.hasPermission(active)) {
                tryNativeAttach();
                return;
            }
        }

        UsbDevice candidate = null;
        for (UsbDevice device : manager.getDeviceList().values()) {
            if (printerInterface(device) != null) {
                candidate = device;
                break;
            }
        }
        if (candidate == null) {
            closeDevice(true);
            status = "未检测到 USB 打印机。请用 OTG 连接打印机并打开打印机电源。";
            return;
        }
        String key = deviceKey(candidate);
        if (!requestAgain && key.equals(permissionDeniedFor)) {
            status = "USB 打印机权限被拒绝。点“重新扫描”可再次授权。";
            return;
        }
        if (manager.hasPermission(candidate)) {
            if (selectedDevice == null || selectedDevice.getDeviceId() != candidate.getDeviceId() ||
                connection == null)
                open(candidate);
            else
                tryNativeAttach();
            return;
        }
        if (key.equals(permissionRequestedFor)) return;
        requestPermission(candidate);
    }

    private void requestPermission(UsbDevice device) {
        permissionRequestedFor = deviceKey(device);
        status = "请允许 WindowsiOS 访问这台 USB 打印机";
        Intent request = new Intent(ACTION_USB_PERMISSION).setPackage(context.getPackageName());
        int flags = PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_MUTABLE;
        PendingIntent pending = PendingIntent.getBroadcast(context, 100, request, flags);
        manager.requestPermission(device, pending);
    }

    private void open(UsbDevice device) {
        closeDevice(true);
        Found found = foundPrinter(device);
        if (found == null) {
            status = "这台 USB 设备没有可用的打印机 bulk 端点。";
            return;
        }
        UsbDeviceConnection opened = manager.openDevice(device);
        if (opened == null) {
            status = "无法打开 USB 打印机。请重新插拔后再试。";
            return;
        }
        if (!opened.claimInterface(found.usbInterface, true)) {
            opened.close();
            status = "无法占用 USB 打印机接口，可能有其他应用正在使用。";
            return;
        }
        DescriptorSet descriptors = descriptors(device, found.usbInterface, opened.getRawDescriptors());
        if (descriptors == null) {
            opened.releaseInterface(found.usbInterface);
            opened.close();
            status = "无法读取 USB 打印机描述符。";
            return;
        }
        selectedDevice = device;
        selectedInterface = found.usbInterface;
        bulkIn = found.in;
        bulkOut = found.out;
        connection = opened;
        generation++;
        transferError = "";
        deviceIdSource = "";
        controlCalls.set(0);
        controlFailures.set(0);
        bulkOutCalls.set(0);
        bulkOutFailures.set(0);
        bulkOutBytes.set(0);
        status = "已连接 " + deviceLabel(device) + "，正在等待 Windows 启动…";
        Log.i(TAG, String.format(Locale.US,
            "USB printer opened: VID:PID=%04X:%04X interface=%d alternate=%d "
                + "class=%d subclass=%d protocol=%d bulkIn=0x%02X/%d bulkOut=0x%02X/%d descriptors=%d",
            device.getVendorId(), device.getProductId(), found.usbInterface.getId(),
            found.usbInterface.getAlternateSetting(), found.usbInterface.getInterfaceClass(),
            found.usbInterface.getInterfaceSubclass(), found.usbInterface.getInterfaceProtocol(),
            found.in.getAddress(), found.in.getMaxPacketSize(), found.out.getAddress(),
            found.out.getMaxPacketSize(), descriptors.configuration.length));
        tryNativeAttach();
    }

    private void tryNativeAttach() {
        if (closed || attached || connection == null || selectedDevice == null ||
            selectedInterface == null || bulkIn == null || bulkOut == null) return;
        DescriptorSet descriptors = descriptors(selectedDevice, selectedInterface,
            connection.getRawDescriptors());
        if (descriptors == null) {
            status = "USB 打印机描述符在接入过程中失效，请重新插拔。";
            return;
        }
        String error = VmNative.usbHostAttach(descriptors.device, descriptors.configuration,
            selectedInterface.getId(), bulkIn.getAddress(), bulkOut.getAddress(),
            descriptors.speed(), this);
        if (error == null) {
            attached = true;
            status = attachedStatus(selectedDevice);
            startReader();
            return;
        }
        status = error;
        handler.removeCallbacks(attachRetry);
        if (error.contains("尚未就绪") && !closed) handler.postDelayed(attachRetry, 750);
    }

    private void startReader() {
        if (reader != null || connection == null || bulkIn == null) return;
        final UsbDeviceConnection activeConnection = connection;
        final UsbEndpoint endpoint = bulkIn;
        final long token = generation;
        reading = true;
        reader = new Thread(() -> {
            byte[] buffer = new byte[READ_SIZE];
            try {
                while (reading && !closed && token == generation) {
                    int count;
                    try {
                        count = activeConnection.bulkTransfer(endpoint, buffer, buffer.length, READ_TIMEOUT_MS);
                    } catch (RuntimeException exception) {
                        Log.w(TAG, "USB printer IN transfer failed", exception);
                        break;
                    }
                    if (count > 0) {
                        byte[] data = Arrays.copyOf(buffer, count);
                        if (!VmNative.usbHostData(data) && reading)
                            Log.w(TAG, "USB printer IN queue is not ready");
                    }
                }
            } finally {
                if (token == generation) reader = null;
            }
        }, "USB-printer-IN");
        reader.start();
    }

    private void closeDevice(boolean updateStatus) {
        handler.removeCallbacks(attachRetry);
        generation++;
        reading = false;
        if (attached) {
            try {
                VmNative.usbHostDetach();
            } catch (RuntimeException exception) {
                Log.w(TAG, "Cannot detach virtual USB printer", exception);
            }
        }
        attached = false;
        UsbDeviceConnection old = connection;
        UsbInterface oldInterface = selectedInterface;
        connection = null;
        selectedDevice = null;
        selectedInterface = null;
        bulkIn = null;
        bulkOut = null;
        if (reader != null) reader.interrupt();
        reader = null;
        if (old != null) {
            if (oldInterface != null) old.releaseInterface(oldInterface);
            old.close();
        }
        if (updateStatus) status = "未检测到 USB 打印机";
    }

    void close() {
        if (closed) return;
        closeDevice(true);
        closed = true;
        if (registered) {
            try {
                context.unregisterReceiver(receiver);
            } catch (IllegalArgumentException ignored) {
                // The process may already have unregistered it while the VM was stopping.
            }
            registered = false;
        }
    }

    private byte[] nativeControl(int requestType, int request, int value, int index,
                                 byte[] data, int length, int timeoutMillis) {
        UsbDeviceConnection active = connection;
        if (active == null || length < 0) return null;
        byte[] buffer = new byte[length];
        if (data != null && data.length > 0 && (requestType & UsbConstants.USB_DIR_IN) == 0)
            System.arraycopy(data, 0, buffer, 0, Math.min(length, data.length));
        int actual;
        try {
            actual = active.controlTransfer(requestType, request, value, index,
                buffer, length, timeoutMillis);
        } catch (RuntimeException exception) {
            controlCalls.incrementAndGet();
            controlFailures.incrementAndGet();
            Log.w(TAG, "USB printer control transfer failed", exception);
            transferError = "控制请求发送失败";
            return printerControlFallback(requestType, request, length);
        }
        controlCalls.incrementAndGet();
        if (actual < 0 || actual > length) {
            controlFailures.incrementAndGet();
            transferError = String.format(Locale.US,
                "控制请求 0x%02X/0x%02X 返回 %d（value=0x%04X、index=0x%04X、长度=%d）",
                requestType, request, actual, value, index, length);
            Log.w(TAG, transferError);
            return printerControlFallback(requestType, request, length);
        }
        if ((requestType & 0xff) == 0xA1 && request == 0x00 && actual == 0) {
            transferError = "USB 打印机没有返回 IEEE 1284 ID";
            Log.w(TAG, transferError);
            return printerControlFallback(requestType, request, length);
        }
        if (requestType == 0xA1 && request == 0x00)
            deviceIdSource = "设备返回（" + actual + " 字节）";
        return actual == 0 ? new byte[0] : Arrays.copyOf(buffer, actual);
    }

    private byte[] printerControlFallback(int requestType, int request, int length) {
        if ((requestType & 0xff) == 0xA1 && request == 0x00) {
            UsbDevice device = selectedDevice;
            byte[] deviceId = compatibilityDeviceId(
                device == null ? null : device.getManufacturerName(),
                device == null ? null : device.getProductName());
            deviceIdSource = "兼容 ID（物理设备请求失败）";
            Log.w(TAG, "USB printer GET_DEVICE_ID failed; using compatibility ID: "
                + new String(deviceId, 2, deviceId.length - 2,
                    StandardCharsets.US_ASCII));
            return length >= deviceId.length ? deviceId : Arrays.copyOf(deviceId, Math.max(0, length));
        }
        if ((requestType & 0xff) == 0xA1 && request == 0x01 && length >= 1) {
            // IEEE 1284 status: selected and no error.
            return new byte[]{0x18};
        }
        if ((requestType & 0xff) == 0x21 && request == 0x02 && length == 0)
            return new byte[0];
        return null;
    }

    static byte[] compatibilityDeviceId(String manufacturer, String model) {
        manufacturer = safeDeviceIdText(manufacturer, "USB");
        model = safeDeviceIdText(model, "USB Printer");
        String value = "MFG:" + manufacturer + ";MDL:" + model
            + ";CLS:PRINTER;DES:USB printer through WindowsiOS;";
        byte[] text = value.getBytes(StandardCharsets.US_ASCII);
        if (text.length > 255) text = Arrays.copyOf(text, 255);
        byte[] result = new byte[text.length + 2];
        result[0] = (byte)(result.length >> 8);
        result[1] = (byte)result.length;
        System.arraycopy(text, 0, result, 2, text.length);
        return result;
    }

    private static String safeDeviceIdText(String value, String fallback) {
        if (value == null) return fallback;
        StringBuilder clean = new StringBuilder(value.length());
        for (int index = 0; index < value.length(); index++) {
            char character = value.charAt(index);
            if (character > 0x20 && character < 0x7f && character != ';')
                clean.append(character);
        }
        return clean.length() == 0 ? fallback : clean.toString();
    }

    private int nativeBulkOut(int endpoint, byte[] data, int length, int timeoutMillis) {
        UsbDeviceConnection active = connection;
        if (active == null || data == null || length < 0 || length > data.length ||
            bulkOut == null || endpoint != bulkOut.getAddress()) return -1;
        try {
            int sent = 0;
            while (sent < length) {
                int step = active.bulkTransfer(
                    bulkOut, data, sent, length - sent, timeoutMillis);
                if (step <= 0) break;
                sent += step;
            }
            bulkOutCalls.incrementAndGet();
            if (sent > 0) {
                bulkOutBytes.addAndGet(sent);
                if (sent != length) {
                    transferError = "打印数据短写：" + sent + "/" + length
                        + " 字节，端点 0x" + String.format(Locale.US, "%02X", endpoint);
                    Log.w(TAG, transferError);
                }
                return sent;
            }
            int failures = bulkOutFailures.incrementAndGet();
            transferError = "打印数据发送失败：端点 0x"
                + String.format(Locale.US, "%02X", endpoint)
                + "，长度 " + length + " 字节，超时 " + timeoutMillis + " ms";
            Log.w(TAG, transferError + "（累计 " + failures + " 次）");
            return -1;
        } catch (RuntimeException exception) {
            bulkOutCalls.incrementAndGet();
            bulkOutFailures.incrementAndGet();
            transferError = "打印数据发送异常";
            Log.w(TAG, "USB printer bulk OUT transfer failed", exception);
            return -1;
        }
    }

    private static DescriptorSet descriptors(UsbDevice device, UsbInterface usbInterface, byte[] raw) {
        byte[] deviceDescriptor = null;
        byte[] configurationDescriptor = null;
        if (raw != null) {
            int deviceAt = findDescriptor(raw, 0, raw.length, 1);
            if (deviceAt >= 0 && raw[deviceAt] >= 18 && deviceAt + raw[deviceAt] <= raw.length)
                deviceDescriptor = Arrays.copyOfRange(raw, deviceAt, deviceAt + raw[deviceAt]);
            int at = deviceAt >= 0 ? deviceAt + raw[deviceAt] : 0;
            while (at >= 0 && at + 4 <= raw.length) {
                int length = raw[at] & 0xff;
                if (length < 2 || at + length > raw.length) break;
                if ((raw[at + 1] & 0xff) == 2) {
                    int total = ushort(raw, at + 2);
                    if (total >= 9 && at + total <= raw.length &&
                        containsInterface(raw, at, total, usbInterface.getId())) {
                        configurationDescriptor = Arrays.copyOfRange(raw, at, at + total);
                        break;
                    }
                }
                if ((raw[at + 1] & 0xff) == 2) at += ushort(raw, at + 2);
                else at += length;
            }
            if (configurationDescriptor == null) {
                at = deviceAt >= 0 ? deviceAt + raw[deviceAt] : 0;
                while (at >= 0 && at + 4 <= raw.length) {
                    int length = raw[at] & 0xff;
                    if (length < 2 || at + length > raw.length) break;
                    if ((raw[at + 1] & 0xff) == 2) {
                        int total = ushort(raw, at + 2);
                        if (total >= 9 && at + total <= raw.length) {
                            configurationDescriptor = Arrays.copyOfRange(raw, at, at + total);
                            break;
                        }
                    }
                    if ((raw[at + 1] & 0xff) == 2) at += ushort(raw, at + 2);
                    else at += length;
                }
            }
        }
        if (deviceDescriptor == null) deviceDescriptor = syntheticDeviceDescriptor(device);
        if (configurationDescriptor == null)
            configurationDescriptor = syntheticConfigurationDescriptor(device, usbInterface);
        if (deviceDescriptor == null || configurationDescriptor == null) return null;
        return new DescriptorSet(deviceDescriptor, configurationDescriptor);
    }

    private static byte[] syntheticDeviceDescriptor(UsbDevice device) {
        byte[] bytes = new byte[18];
        bytes[0] = 18;
        bytes[1] = 1;
        putUshort(bytes, 2, 0x0200);
        bytes[4] = (byte)device.getDeviceClass();
        bytes[5] = (byte)device.getDeviceSubclass();
        bytes[6] = (byte)device.getDeviceProtocol();
        bytes[7] = 64;
        putUshort(bytes, 8, device.getVendorId());
        putUshort(bytes, 10, device.getProductId());
        putUshort(bytes, 12, 0x0100);
        bytes[14] = 0;
        bytes[15] = 0;
        bytes[16] = 0;
        bytes[17] = (byte)Math.max(1, device.getConfigurationCount());
        return bytes;
    }

    private static byte[] syntheticConfigurationDescriptor(UsbDevice device, UsbInterface selected) {
        int interfaces = Math.max(1, device.getInterfaceCount());
        int total = 9;
        for (int index = 0; index < interfaces; index++) {
            UsbInterface value = index < device.getInterfaceCount() ? device.getInterface(index) : selected;
            total += 9 + 7 * value.getEndpointCount();
        }
        byte[] bytes = new byte[total];
        bytes[0] = 9;
        bytes[1] = 2;
        putUshort(bytes, 2, total);
        bytes[4] = (byte)interfaces;
        bytes[5] = 1;
        bytes[7] = (byte)0xa0;
        bytes[8] = 50;
        int at = 9;
        for (int index = 0; index < interfaces; index++) {
            UsbInterface value = index < device.getInterfaceCount() ? device.getInterface(index) : selected;
            bytes[at] = 9;
            bytes[at + 1] = 4;
            bytes[at + 2] = (byte)value.getId();
            bytes[at + 3] = (byte)value.getAlternateSetting();
            bytes[at + 4] = (byte)value.getEndpointCount();
            bytes[at + 5] = (byte)value.getInterfaceClass();
            bytes[at + 6] = (byte)value.getInterfaceSubclass();
            bytes[at + 7] = (byte)value.getInterfaceProtocol();
            at += 9;
            for (int endpointIndex = 0; endpointIndex < value.getEndpointCount(); endpointIndex++) {
                UsbEndpoint endpoint = value.getEndpoint(endpointIndex);
                bytes[at] = 7;
                bytes[at + 1] = 5;
                bytes[at + 2] = (byte)endpoint.getAddress();
                bytes[at + 3] = (byte)endpoint.getAttributes();
                putUshort(bytes, at + 4, endpoint.getMaxPacketSize());
                bytes[at + 6] = (byte)endpoint.getInterval();
                at += 7;
            }
        }
        return bytes;
    }

    private static boolean containsInterface(byte[] raw, int start, int total, int number) {
        int at = start + 9, end = start + total;
        while (at + 2 <= end) {
            int length = raw[at] & 0xff;
            if (length < 2 || at + length > end) return false;
            if ((raw[at + 1] & 0xff) == 4 && at + 3 <= end &&
                (raw[at + 2] & 0xff) == number) return true;
            at += length;
        }
        return false;
    }

    private static int findDescriptor(byte[] raw, int start, int end, int type) {
        int at = start;
        while (at + 2 <= end) {
            int length = raw[at] & 0xff;
            if (length < 2 || at + length > end) return -1;
            if ((raw[at + 1] & 0xff) == type) return at;
            at += length;
        }
        return -1;
    }

    private static int ushort(byte[] bytes, int at) {
        return (bytes[at] & 0xff) | (bytes[at + 1] & 0xff) << 8;
    }

    private static void putUshort(byte[] bytes, int at, int value) {
        bytes[at] = (byte)value;
        bytes[at + 1] = (byte)(value >> 8);
    }

    private static UsbInterface printerInterface(UsbDevice device) {
        Found found = foundPrinter(device);
        return found == null ? null : found.usbInterface;
    }

    private static Found foundPrinter(UsbDevice device) {
        for (int index = 0; index < device.getInterfaceCount(); index++) {
            UsbInterface value = device.getInterface(index);
            if (value.getInterfaceClass() != UsbConstants.USB_CLASS_PRINTER) continue;
            UsbEndpoint in = null, out = null;
            for (int endpointIndex = 0; endpointIndex < value.getEndpointCount(); endpointIndex++) {
                UsbEndpoint endpoint = value.getEndpoint(endpointIndex);
                if (endpoint.getType() != UsbConstants.USB_ENDPOINT_XFER_BULK) continue;
                if (endpoint.getDirection() == UsbConstants.USB_DIR_IN) {
                    if (in == null) in = endpoint;
                } else if (out == null) {
                    out = endpoint;
                }
            }
            if (in != null && out != null) return new Found(value, in, out);
        }
        return null;
    }

    private static UsbDevice parcelableDevice(Intent intent) {
        if (Build.VERSION.SDK_INT >= 33)
            return intent.getParcelableExtra(UsbManager.EXTRA_DEVICE, UsbDevice.class);
        @SuppressWarnings("deprecation")
        UsbDevice device = intent.getParcelableExtra(UsbManager.EXTRA_DEVICE);
        return device;
    }

    private static String deviceKey(UsbDevice device) {
        return device.getDeviceId() + ":" + device.getVendorId() + ":" + device.getProductId();
    }

    private static String deviceLabel(UsbDevice device) {
        return String.format(Locale.US, "USB 打印机 %04X:%04X", device.getVendorId(), device.getProductId());
    }

    private static String attachedStatus(UsbDevice device) {
        return deviceLabel(device) + " 已连接到虚拟机。请在 Windows 中选择匹配的打印驱动。";
    }

    private static final class Found {
        final UsbInterface usbInterface;
        final UsbEndpoint in;
        final UsbEndpoint out;

        Found(UsbInterface usbInterface, UsbEndpoint in, UsbEndpoint out) {
            this.usbInterface = usbInterface;
            this.in = in;
            this.out = out;
        }
    }

    private static final class DescriptorSet {
        final byte[] device;
        final byte[] configuration;

        DescriptorSet(byte[] device, byte[] configuration) {
            this.device = device;
            this.configuration = configuration;
        }

        int speed() {
            return device.length >= 4 && ushort(device, 2) >= 0x0200 ? 3 : 1;
        }
    }
}

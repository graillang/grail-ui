package ml.grail.ui;

import android.Manifest;
import android.app.Dialog;
import android.app.NativeActivity;
import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.content.ActivityNotFoundException;
import android.content.ClipData;
import android.content.Context;
import android.content.Intent;
import android.database.Cursor;
import android.content.pm.ActivityInfo;
import android.content.pm.PackageManager;
import android.graphics.Bitmap;
import android.graphics.ImageDecoder;
import android.net.ConnectivityManager;
import android.net.LinkAddress;
import android.net.LinkProperties;
import android.net.Network;
import android.net.NetworkCapabilities;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import java.net.Inet4Address;
import java.net.Inet6Address;
import java.net.InetAddress;
import java.util.Collections;
import android.os.VibrationEffect;
import android.os.Vibrator;
import android.view.WindowInsetsController;
import android.speech.RecognitionListener;
import android.speech.RecognizerIntent;
import android.speech.SpeechRecognizer;
import android.provider.MediaStore;
import android.provider.OpenableColumns;
import java.util.ArrayList;
import java.util.List;
import android.text.Editable;
import android.text.InputType;
import static android.view.ViewGroup.LayoutParams.MATCH_PARENT;
import static android.view.ViewGroup.LayoutParams.WRAP_CONTENT;
import android.view.Gravity;
import android.view.KeyEvent;
import android.view.View;
import android.view.ViewGroup;
import android.view.inputmethod.BaseInputConnection;
import android.view.inputmethod.EditorInfo;
import android.view.inputmethod.InputConnection;
import android.view.inputmethod.InputMethodManager;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.MediaController;
import android.widget.TextView;
import android.widget.Toast;
import android.widget.VideoView;
import java.io.DataInputStream;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import android.security.keystore.KeyGenParameterSpec;
import android.security.keystore.KeyProperties;
import java.io.FileInputStream;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.security.KeyStore;
import javax.crypto.Cipher;
import javax.crypto.KeyGenerator;
import javax.crypto.SecretKey;
import javax.crypto.spec.GCMParameterSpec;
import java.util.ArrayList;

/**
 * A native activity with a text field for the keyboard: autocorrection, gestures, voice and
 * composing scripts need an InputConnection, which NativeActivity lacks. The field is invisible.
 * It keeps the text typed since the caret last moved, and each change reaches the UI as the
 * backspaces and text that make the same edit at its caret (grail_android.c).
 */
public class GrailActivity extends NativeActivity {
    private static final int PICK = 1;
    private static final int REQ_AUDIO = 2;
    private static final int REQ_NOTIF = 3;
    private static final String NOTIF_CHANNEL_ID = "borg_alerts";
    private boolean askedNotifPerm;
    private int nextNotifId = 1000;

    private Field field;
    private Dialog mediaDialog;
    private VideoView mediaVideo;
    private Runnable removeBackCallback;
    private SpeechRecognizer recognizer;
    private boolean pendingDictate;
    private boolean dictating;
    private boolean stoppingDictate;
    private String lastPartial = "";
    private final Handler mainHandler = new Handler(Looper.getMainLooper());
    private Runnable stopTimeout;
    private ConnectivityManager connectivityManager;
    private ConnectivityManager.NetworkCallback netCallback;
    private final Object netLock = new Object();
    private boolean netSeenInitial;
    private long activeNetHandle = -1L;
    private int activeNetCapsSig = -1;
    private String activeNetLinkSig = null;
    private long bgAtElapsedMs = 0L;

    private static native void edit(int backspaces, String text);

    private static native void key(int code);

    private static native void link();

    private static native void netChanged();

    private static native void resumedWithBgMs(long bgMs);

    private static native void picked(String path);

    private static native void dictateState(int state);

    private static native void dictated(String text, String error);

    private static native void pushToken(String token);

    private static native void insets(float left, float top, float right, float bottom);

    public static void reportPushToken(String token) {
        if (token != null && !token.isEmpty()) pushToken(token);
    }

    private static final String KEYSTORE_ALIAS = "ml.borg.master_key";

    private SecretKey lookupMasterKey() throws Exception {
        KeyStore ks = KeyStore.getInstance("AndroidKeyStore");
        ks.load(null);
        if (!ks.containsAlias(KEYSTORE_ALIAS)) {
            return null;
        }
        return (SecretKey) ks.getKey(KEYSTORE_ALIAS, null);
    }

    private SecretKey getOrCreateMasterKey() throws Exception {
        SecretKey existing = lookupMasterKey();
        if (existing != null) {
            return existing;
        }
        KeyGenerator kg = KeyGenerator.getInstance(KeyProperties.KEY_ALGORITHM_AES, "AndroidKeyStore");
        kg.init(new KeyGenParameterSpec.Builder(
                KEYSTORE_ALIAS,
                KeyProperties.PURPOSE_ENCRYPT | KeyProperties.PURPOSE_DECRYPT)
                .setBlockModes(KeyProperties.BLOCK_MODE_GCM)
                .setEncryptionPaddings(KeyProperties.ENCRYPTION_PADDING_NONE)
                .setKeySize(256)
                .build());
        return kg.generateKey();
    }

    private File secretFile(String key) {
        File dir = new File(getNoBackupFilesDir(), "secrets");
        if (!dir.exists()) dir.mkdirs();
        StringBuilder safe = new StringBuilder();
        for (int i = 0; i < key.length(); i++) {
            char c = key.charAt(i);
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.') {
                safe.append(c);
            } else {
                safe.append('_');
            }
        }
        return new File(dir, safe.toString() + ".enc");
    }

    public boolean secretSet(String key, byte[] data) {
        try {
            Cipher cipher = Cipher.getInstance("AES/GCM/NoPadding");
            cipher.init(Cipher.ENCRYPT_MODE, getOrCreateMasterKey());
            byte[] iv = cipher.getIV();
            byte[] ct = cipher.doFinal(data);
            File f = secretFile(key);
            File tmp = new File(f.getParentFile(), f.getName() + ".tmp");
            try (FileOutputStream out = new FileOutputStream(tmp)) {
                out.write(iv.length);
                out.write(iv);
                out.write(ct);
                out.getFD().sync();
            }
            return tmp.renameTo(f);
        } catch (Exception e) {
            return false;
        }
    }

    /**
     * Reads an encrypted secret without ever generating a new master key.
     * Returns >= 0 byte count on success, -1 if genuinely absent, or -2 if the keystore is
     * temporarily unavailable, the master key alias was invalidated, or decryption/IO failed.
     */
    public int secretRead(String key, byte[] out) {
        if (key == null || key.isEmpty() || out == null) return -2;
        File f = secretFile(key);
        if (!f.exists()) return -1;
        if (!f.isFile()) return -2;
        byte[] raw;
        try {
            long flen = f.length();
            if (flen < 2 || flen > 1024 * 1024) return -2;
            raw = new byte[(int) flen];
            try (FileInputStream in = new FileInputStream(f)) {
                int off = 0;
                while (off < raw.length) {
                    int n = in.read(raw, off, raw.length - off);
                    if (n <= 0) break;
                    off += n;
                }
                if (off != raw.length) return -2;
            }
        } catch (Exception e) {
            return -2;
        }
        int ivLen = raw[0] & 0xff;
        if (ivLen < 12 || 1 + ivLen >= raw.length) return -2;
        for (int attempt = 0; attempt < 2; attempt++) {
            try {
                SecretKey mk = lookupMasterKey();
                if (mk == null) return -2;
                Cipher cipher = Cipher.getInstance("AES/GCM/NoPadding");
                cipher.init(Cipher.DECRYPT_MODE, mk, new GCMParameterSpec(128, raw, 1, ivLen));
                byte[] pt = cipher.doFinal(raw, 1 + ivLen, raw.length - 1 - ivLen);
                if (pt.length > out.length) return -2;
                System.arraycopy(pt, 0, out, 0, pt.length);
                return pt.length;
            } catch (Exception e) {
                if (attempt == 0) {
                    try { Thread.sleep(25); } catch (InterruptedException ignored) {}
                }
            }
        }
        return -2;
    }

    public byte[] secretGet(String key) {
        byte[] buf = new byte[4096];
        int n = secretRead(key, buf);
        if (n < 0) return null;
        byte[] res = new byte[n];
        System.arraycopy(buf, 0, res, 0, n);
        return res;
    }

    public boolean secretDel(String key) {
        File f = secretFile(key);
        return !f.exists() || f.delete();
    }

    @Override
    protected void onCreate(Bundle state) {
        // NativeActivity opens the library itself, which does not bind native methods.
        try {
            ActivityInfo info = getPackageManager().getActivityInfo(getComponentName(), PackageManager.GET_META_DATA);
            System.loadLibrary(info.metaData.getString("android.app.lib_name"));
        } catch (PackageManager.NameNotFoundException e) {
            throw new IllegalStateException(e);
        }
        super.onCreate(state);
        installCrashLog();
        if (Build.VERSION.SDK_INT >= 33) {
            // Default priority leaves the IME first refusal. Only a committed gesture navigates.
            android.window.OnBackInvokedDispatcher dispatcher = getOnBackInvokedDispatcher();
            android.window.OnBackInvokedCallback back = () -> key(KeyEvent.KEYCODE_BACK);
            dispatcher.registerOnBackInvokedCallback(android.window.OnBackInvokedDispatcher.PRIORITY_DEFAULT, back);
            removeBackCallback = () -> dispatcher.unregisterOnBackInvokedCallback(back);
        }
        applyDarkSystemBars();
        if (Build.VERSION.SDK_INT >= 30) {
            View decor = getWindow().getDecorView();
            if (decor != null) {
                decor.setOnApplyWindowInsetsListener((v, wi) -> {
                    int mask = android.view.WindowInsets.Type.systemBars()
                            | android.view.WindowInsets.Type.displayCutout()
                            | android.view.WindowInsets.Type.ime();
                    android.graphics.Insets box = wi.getInsets(mask);
                    insets((float) box.left, (float) box.top, (float) box.right, (float) box.bottom);
                    return v.onApplyWindowInsets(wi);
                });
                decor.requestApplyInsets();
            }
        }
        ensureNotificationChannel();
        field = new Field(this);
        field.setFocusable(false); // or the system brings the keyboard up with the window
        addContentView(field, new ViewGroup.LayoutParams(1, 1));
        registerNetworkWatch();
    }

    @SuppressWarnings("deprecation")
    private void applyDarkSystemBars() {
        try {
            getWindow().setStatusBarColor(0xFF120F10);
            getWindow().setNavigationBarColor(0xFF120F10);
            View decor = getWindow().getDecorView();
            if (decor != null) {
                WindowInsetsController wic = decor.getWindowInsetsController();
                if (wic != null) {
                    wic.setSystemBarsAppearance(
                            0,
                            WindowInsetsController.APPEARANCE_LIGHT_STATUS_BARS
                                    | WindowInsetsController.APPEARANCE_LIGHT_NAVIGATION_BARS);
                }
            }
        } catch (RuntimeException ignored) {}
    }

    private void ensureNotificationChannel() {
        try {
            NotificationManager nm = getSystemService(NotificationManager.class);
            if (nm == null) return;
            NotificationChannel ch = new NotificationChannel(
                    NOTIF_CHANNEL_ID, "Borg Alerts", NotificationManager.IMPORTANCE_HIGH);
            ch.setDescription("Approval requests and task completions from Borg");
            nm.createNotificationChannel(ch);
        } catch (RuntimeException ignored) {}
    }

    /** Called by native code: posts a local notification and/or subtle haptic alert. */
    public void showAlert(String title, String body, boolean sound) {
        runOnUiThread(() -> {
            if (sound) {
                try {
                    Vibrator v = getSystemService(Vibrator.class);
                    if (v != null && v.hasVibrator()) {
                        v.vibrate(VibrationEffect.createPredefined(VibrationEffect.EFFECT_CLICK));
                    }
                } catch (RuntimeException ignored) {}
            }
            if (title == null || title.isEmpty()) return;
            if (Build.VERSION.SDK_INT >= 33
                    && checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS) != PackageManager.PERMISSION_GRANTED) {
                if (!askedNotifPerm) {
                    askedNotifPerm = true;
                    requestPermissions(new String[]{Manifest.permission.POST_NOTIFICATIONS}, REQ_NOTIF);
                }
                return;
            }
            try {
                NotificationManager nm = getSystemService(NotificationManager.class);
                if (nm == null) return;
                Intent open = new Intent(this, GrailActivity.class);
                open.setFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP | Intent.FLAG_ACTIVITY_CLEAR_TOP);
                PendingIntent pi = PendingIntent.getActivity(
                        this, 0, open, PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE);
                Notification n = new Notification.Builder(this, NOTIF_CHANNEL_ID)
                        .setSmallIcon(getApplicationInfo().icon)
                        .setContentTitle(title)
                        .setContentText(body != null ? body : "")
                        .setAutoCancel(true)
                        .setContentIntent(pi)
                        .build();
                nm.notify(nextNotifId++, n);
            } catch (RuntimeException ignored) {}
        });
    }

    private static int capsFingerprint(NetworkCapabilities caps) {
        if (caps == null) return 0;
        int sig = 0;
        if (caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI)) sig |= 1;
        if (caps.hasTransport(NetworkCapabilities.TRANSPORT_CELLULAR)) sig |= 2;
        if (caps.hasTransport(NetworkCapabilities.TRANSPORT_ETHERNET)) sig |= 4;
        if (caps.hasTransport(NetworkCapabilities.TRANSPORT_VPN)) sig |= 8;
        if (caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET)) sig |= 16;
        if (caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_VALIDATED)) sig |= 32;
        if (caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_NOT_VPN)) sig |= 64;
        return sig;
    }

    private static String linkFingerprint(LinkProperties props) {
        if (props == null) return "";
        String iface = props.getInterfaceName();
        ArrayList<String> v4 = new ArrayList<>();
        boolean hasGlobalV6 = false;
        for (LinkAddress la : props.getLinkAddresses()) {
            InetAddress addr = la.getAddress();
            if (addr == null || addr.isLoopbackAddress() || addr.isLinkLocalAddress()) continue;
            if (addr instanceof Inet4Address) {
                v4.add(addr.getHostAddress());
            } else if (addr instanceof Inet6Address) {
                hasGlobalV6 = true;
            }
        }
        Collections.sort(v4);
        StringBuilder sb = new StringBuilder();
        sb.append(iface != null ? iface : "");
        sb.append('|');
        for (int i = 0; i < v4.size(); i++) {
            if (i > 0) sb.append(',');
            sb.append(v4.get(i));
        }
        sb.append(hasGlobalV6 ? "|v6" : "|no6");
        return sb.toString();
    }

    private void registerNetworkWatch() {
        try {
            ConnectivityManager cm = getSystemService(ConnectivityManager.class);
            if (cm == null) return;
            ConnectivityManager.NetworkCallback cb = new ConnectivityManager.NetworkCallback() {
                @Override
                public void onAvailable(Network network) {
                    long handle = network.getNetworkHandle();
                    int cSig = -1;
                    String lSig = null;
                    try { cSig = capsFingerprint(cm.getNetworkCapabilities(network)); } catch (RuntimeException ignored) {}
                    try { lSig = linkFingerprint(cm.getLinkProperties(network)); } catch (RuntimeException ignored) {}
                    boolean fire = false;
                    synchronized (netLock) {
                        if (!netSeenInitial) {
                            netSeenInitial = true;
                            activeNetHandle = handle;
                            if (cSig >= 0) activeNetCapsSig = cSig;
                            if (lSig != null) activeNetLinkSig = lSig;
                            return;
                        }
                        if (handle != activeNetHandle
                                || (cSig >= 0 && cSig != activeNetCapsSig)
                                || (lSig != null && !lSig.equals(activeNetLinkSig))) {
                            activeNetHandle = handle;
                            if (cSig >= 0) activeNetCapsSig = cSig;
                            if (lSig != null) activeNetLinkSig = lSig;
                            fire = true;
                        }
                    }
                    if (fire) netChanged();
                }

                @Override
                public void onLost(Network network) {
                    long handle = network.getNetworkHandle();
                    boolean fire = false;
                    synchronized (netLock) {
                        netSeenInitial = true;
                        if (activeNetHandle == -1L || handle == activeNetHandle) {
                            activeNetHandle = -1L;
                            activeNetCapsSig = -1;
                            activeNetLinkSig = null;
                            fire = true;
                        }
                    }
                    if (fire) netChanged();
                }

                @Override
                public void onCapabilitiesChanged(Network network, NetworkCapabilities caps) {
                    long handle = network.getNetworkHandle();
                    int cSig = capsFingerprint(caps);
                    boolean fire = false;
                    synchronized (netLock) {
                        if (!netSeenInitial) {
                            netSeenInitial = true;
                            activeNetHandle = handle;
                            activeNetCapsSig = cSig;
                            return;
                        }
                        if (handle != activeNetHandle || cSig != activeNetCapsSig) {
                            activeNetHandle = handle;
                            activeNetCapsSig = cSig;
                            fire = true;
                        }
                    }
                    if (fire) netChanged();
                }

                @Override
                public void onLinkPropertiesChanged(Network network, LinkProperties props) {
                    long handle = network.getNetworkHandle();
                    String lSig = linkFingerprint(props);
                    boolean fire = false;
                    synchronized (netLock) {
                        if (!netSeenInitial) {
                            netSeenInitial = true;
                            activeNetHandle = handle;
                            activeNetLinkSig = lSig;
                            return;
                        }
                        if (handle != activeNetHandle || !lSig.equals(activeNetLinkSig)) {
                            activeNetHandle = handle;
                            activeNetLinkSig = lSig;
                            fire = true;
                        }
                    }
                    if (fire) netChanged();
                }
            };
            cm.registerDefaultNetworkCallback(cb);
            connectivityManager = cm;
            netCallback = cb;
        } catch (RuntimeException ignored) {
            // Missing permission or system restriction; fall back to resume probes.
        }
    }

    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        setIntent(intent);
        link(); // it arrived while the app is open, which may change no focus
    }

    /** Called by native code: asks for one or more images or files via the system picker. */
    public void pick() {
        runOnUiThread(() -> {
            Intent ask = new Intent(Intent.ACTION_OPEN_DOCUMENT)
                    .addCategory(Intent.CATEGORY_OPENABLE)
                    .setType("*/*")
                    .putExtra(Intent.EXTRA_ALLOW_MULTIPLE, true);
            try {
                startActivityForResult(ask, PICK);
            } catch (ActivityNotFoundException e) {
                Intent fallback = new Intent(Intent.ACTION_GET_CONTENT)
                        .addCategory(Intent.CATEGORY_OPENABLE)
                        .setType("*/*")
                        .putExtra(Intent.EXTRA_ALLOW_MULTIPLE, true);
                try {
                    startActivityForResult(fallback, PICK);
                } catch (ActivityNotFoundException e2) {
                    picked(null);
                }
            }
        });
    }

    @Override
    protected void onActivityResult(int request, int result, Intent data) {
        super.onActivityResult(request, result, data);
        if (request != PICK) return;
        if (result != RESULT_OK || data == null) {
            picked(null);
            return;
        }
        List<Uri> uris = new ArrayList<>();
        ClipData clip = data.getClipData();
        if (clip != null) {
            for (int i = 0; i < clip.getItemCount() && uris.size() < 16; i++) {
                Uri u = clip.getItemAt(i).getUri();
                if (u != null) uris.add(u);
            }
        } else if (data.getData() != null) {
            uris.add(data.getData());
        }
        if (uris.isEmpty()) {
            picked(null);
            return;
        }
        new Thread(() -> {
            File root = new File(getCacheDir(), "picked");
            deleteTree(root);
            root.mkdirs();
            StringBuilder sb = new StringBuilder();
            for (int i = 0; i < uris.size(); i++) {
                String p = copy(uris.get(i), root, i);
                if (p != null && !p.isEmpty()) {
                    if (sb.length() > 0) sb.append('\n');
                    sb.append(p);
                }
            }
            picked(sb.length() > 0 ? sb.toString() : null);
        }).start();
    }

    private static void deleteTree(File f) {
        if (f == null || !f.exists()) return;
        File[] kids = f.listFiles();
        if (kids != null) {
            for (File k : kids) deleteTree(k);
        }
        f.delete();
    }

    private String queryDisplayName(Uri uri, int idx) {
        String name = null;
        try (Cursor c = getContentResolver().query(uri, new String[]{OpenableColumns.DISPLAY_NAME}, null, null, null)) {
            if (c != null && c.moveToFirst()) {
                int col = c.getColumnIndex(OpenableColumns.DISPLAY_NAME);
                if (col >= 0) name = c.getString(col);
            }
        } catch (RuntimeException ignored) {}
        if (name == null || name.isEmpty()) {
            String seg = uri.getLastPathSegment();
            if (seg != null) {
                int slash = seg.lastIndexOf('/');
                name = slash >= 0 ? seg.substring(slash + 1) : seg;
            }
        }
        if (name == null) name = "";
        StringBuilder clean = new StringBuilder();
        for (int i = 0; i < name.length() && clean.length() < 120; i++) {
            char ch = name.charAt(i);
            if (ch == '/' || ch == '\\' || ch == '\0' || ch == '\r' || ch == '\n' || ch < 32) {
                clean.append('_');
            } else {
                clean.append(ch);
            }
        }
        String s = clean.toString().trim();
        while (s.startsWith(".")) s = s.substring(1);
        return s.isEmpty() ? ("attachment_" + idx) : s;
    }

    /** Copies any selected file verbatim (transcoding exotic image formats like HEIC to upright JPEG). */
    private String copy(Uri uri, File root, int idx) {
        String mime = null;
        try { mime = getContentResolver().getType(uri); } catch (RuntimeException ignored) {}
        String name = queryDisplayName(uri, idx);
        boolean exoticImage = mime != null && mime.startsWith("image/")
                && !mime.equals("image/png") && !mime.equals("image/jpeg")
                && !mime.equals("image/webp") && !mime.equals("image/gif");
        if (exoticImage && !name.toLowerCase().endsWith(".jpg") && !name.toLowerCase().endsWith(".jpeg")) {
            name = name + ".jpg";
        }
        File slot = new File(root, String.valueOf(idx));
        slot.mkdirs();
        File file = new File(slot, name);
        try (OutputStream out = new FileOutputStream(file)) {
            if (exoticImage) {
                Bitmap image = ImageDecoder.decodeBitmap(ImageDecoder.createSource(getContentResolver(), uri), (decoder, info, source) -> {
                    decoder.setAllocator(ImageDecoder.ALLOCATOR_SOFTWARE);
                    int side = Math.max(info.getSize().getWidth(), info.getSize().getHeight());
                    if (side > 4096) decoder.setTargetSampleSize((side + 4095) / 4096);
                });
                if (!image.compress(Bitmap.CompressFormat.JPEG, 90, out)) return null;
            } else {
                try (InputStream in = getContentResolver().openInputStream(uri)) {
                    if (in == null) return null;
                    byte[] part = new byte[65536];
                    long total = 0;
                    for (int n; (n = in.read(part)) > 0; ) {
                        total += n;
                        if (total > 52428800L) return null;
                        out.write(part, 0, n);
                    }
                    if (total == 0) return null;
                }
            }
            return file.getPath();
        } catch (IOException | RuntimeException e) {
            return null;
        }
    }

    /** Only the app's local, content-addressed media cache. Never parse caller input as a URI. */
    public boolean playMedia(String path) {
        File file = new File(path);
        File root = getFilesDir();
        String relative = "borg/v2/blob-cache/" + file.getName();
        if (!file.equals(new File(root, relative))
                || !file.getName().matches("[0-9a-f]{64}\\.(mp4|m4a|mov|webm|mkv|aac|mp3|ogg|flac|wav)")) return false;
        try {
            if (!file.getCanonicalFile().equals(new File(root.getCanonicalFile(), relative))
                    || !file.isFile() || file.length() > (32L << 20)) return false;
            // A playlist renamed to a media extension must not reach the player.
            byte[] header = new byte[12];
            try (DataInputStream in = new DataInputStream(new FileInputStream(file))) { in.readFully(header); }
            String h = new String(header, StandardCharsets.ISO_8859_1);
            if (!(h.startsWith("ftyp", 4) || h.startsWith("moov", 4) || h.startsWith("mdat", 4)
                    || h.startsWith("\u001aE\u00df\u00a3") || h.startsWith("OggS") || h.startsWith("fLaC")
                    || (h.startsWith("RIFF") && h.startsWith("WAVE", 8)) || h.startsWith("ID3")
                    || (header[0] == -1 && (header[1] & 0xe0) == 0xe0))) return false;
        } catch (IOException e) {
            return false;
        }
        runOnUiThread(() -> showMedia(file));
        return true;
    }

    private void showMedia(File file) {
        if (mediaDialog != null || isFinishing() || isDestroyed() || !hasWindowFocus()) return;
        Dialog dialog = new Dialog(this, android.R.style.Theme_DeviceDefault_NoActionBar);
        Context context = dialog.getContext();
        FrameLayout frame = new FrameLayout(context);
        frame.setFitsSystemWindows(true);
        frame.setBackgroundColor(0xff000000);
        VideoView video = new VideoView(context);
        frame.addView(video, new FrameLayout.LayoutParams(MATCH_PARENT, MATCH_PARENT, Gravity.CENTER));
        TextView audio = new TextView(context);
        audio.setText("Audio");
        audio.setTextSize(20);
        audio.setVisibility(View.GONE);
        frame.addView(audio, new FrameLayout.LayoutParams(WRAP_CONTENT, WRAP_CONTENT, Gravity.CENTER));
        MediaController controls = new MediaController(context) {
            @Override public void show(int timeout) {
                super.show(audio.getVisibility() == View.VISIBLE ? 0 : timeout);
            }
        };
        video.setMediaController(controls);
        Button close = new Button(context);
        close.setText("Close");
        close.setOnClickListener(v -> dialog.dismiss());
        frame.addView(close, new FrameLayout.LayoutParams(WRAP_CONTENT, WRAP_CONTENT, Gravity.TOP | Gravity.START));
        dialog.setContentView(frame);
        dialog.setOnDismissListener(d -> {
            controls.hide();
            video.stopPlayback();
            mediaDialog = null;
            mediaVideo = null;
        });
        video.setOnPreparedListener(mp -> {
            audio.setVisibility(mp.getVideoWidth() == 0 ? View.VISIBLE : View.GONE);
            video.post(() -> { if (dialog.isShowing()) controls.show(); });
        });
        video.setOnCompletionListener(mp -> controls.show(0));
        video.setOnErrorListener((mp, what, extra) -> {
            dialog.dismiss();
            Toast.makeText(this, "Unable to play this media", Toast.LENGTH_SHORT).show();
            return true;
        });
        mediaDialog = dialog;
        mediaVideo = video;
        dialog.show();
        video.setVideoURI(Uri.fromFile(file));
        video.start(); // the caller's Play tap; never restart on resume
    }

    /** Called by native code: shows or hides the keyboard. */
    public void typing(boolean on) {
        runOnUiThread(() -> {
            InputMethodManager keyboard = getSystemService(InputMethodManager.class);
            if (on) {
                field.setFocusable(true);
                field.setFocusableInTouchMode(true);
                field.forget();
                field.requestFocus();
                if (keyboard != null && !keyboard.showSoftInput(field, InputMethodManager.SHOW_IMPLICIT)) {
                    field.post(() -> {
                        if (field.isFocusable()) {
                            field.requestFocus();
                            keyboard.showSoftInput(field, InputMethodManager.SHOW_IMPLICIT);
                        }
                    });
                }
            } else {
                if (keyboard != null) keyboard.hideSoftInputFromWindow(field.getWindowToken(), 0);
                field.clearFocus();
                field.setFocusable(false);
            }
        });
    }

    /** Called by native code when the caret moved or the text changed other than by typing. */
    public void forget() {
        runOnUiThread(() -> field.forget());
    }

    @Override
    protected void onStart() {
        super.onStart();
        if (bgAtElapsedMs > 0L) {
            long elapsed = SystemClock.elapsedRealtime() - bgAtElapsedMs;
            bgAtElapsedMs = 0L;
            resumedWithBgMs(elapsed > 0L ? elapsed : 0L);
        }
    }

    @Override
    protected void onStop() {
        bgAtElapsedMs = SystemClock.elapsedRealtime();
        super.onStop();
    }

    @Override
    protected void onPause() {
        if (mediaVideo != null) mediaVideo.pause();
        super.onPause();
        if (dictating || pendingDictate) {
            pendingDictate = false;
            teardownDictate();
            dictateState(0);
        }
    }

    @Override
    @SuppressWarnings("deprecation")
    public void onBackPressed() {
        key(KeyEvent.KEYCODE_BACK);
    }

    @Override
    protected void onDestroy() {
        if (mediaDialog != null) mediaDialog.dismiss();
        if (removeBackCallback != null) {
            removeBackCallback.run();
            removeBackCallback = null;
        }
        pendingDictate = false;
        teardownDictate();
        if (connectivityManager != null && netCallback != null) {
            try { connectivityManager.unregisterNetworkCallback(netCallback); } catch (RuntimeException ignored) {}
            netCallback = null;
            connectivityManager = null;
        }
        super.onDestroy();
    }

    /** Called by native code: starts voice dictation using Android's SpeechRecognizer. */
    public void dictateStart() {
        runOnUiThread(() -> {
            cancelStopTimeout();
            if (checkSelfPermission(Manifest.permission.RECORD_AUDIO) != PackageManager.PERMISSION_GRANTED) {
                pendingDictate = true;
                dictateState(1);
                requestPermissions(new String[]{Manifest.permission.RECORD_AUDIO}, REQ_AUDIO);
                return;
            }
            beginDictate();
        });
    }

    /** Called by native code: stops listening and flushes final transcription. */
    public void dictateStop() {
        runOnUiThread(() -> {
            pendingDictate = false;
            if (!dictating || recognizer == null) {
                String fallback = lastPartial.trim();
                teardownDictate();
                if (!fallback.isEmpty()) dictated(fallback, null);
                else dictateState(0);
                return;
            }
            stoppingDictate = true;
            dictateState(2);
            try {
                recognizer.stopListening();
            } catch (RuntimeException e) {
                String fallback = lastPartial.trim();
                teardownDictate();
                dictated(fallback.isEmpty() ? null : fallback, fallback.isEmpty() ? "No speech detected" : null);
                return;
            }
            cancelStopTimeout();
            stopTimeout = () -> {
                if (!dictating) return;
                String fallback = lastPartial.trim();
                teardownDictate();
                dictated(fallback.isEmpty() ? null : fallback, fallback.isEmpty() ? "No speech detected" : null);
            };
            mainHandler.postDelayed(stopTimeout, 2500L);
        });
    }

    /** Called by native code: cancels any in-progress dictation without inserting text. */
    public void dictateCancel() {
        runOnUiThread(() -> {
            pendingDictate = false;
            teardownDictate();
            dictateState(0);
        });
    }

    @Override
    public void onRequestPermissionsResult(int requestCode, String[] permissions, int[] grantResults) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults);
        if (requestCode != REQ_AUDIO || !pendingDictate) return;
        pendingDictate = false;
        boolean ok = grantResults != null && grantResults.length > 0
                && grantResults[0] == PackageManager.PERMISSION_GRANTED;
        if (ok) beginDictate();
        else dictated(null, "Microphone permission denied");
    }

    private void cancelStopTimeout() {
        if (stopTimeout != null) {
            mainHandler.removeCallbacks(stopTimeout);
            stopTimeout = null;
        }
    }

    private void teardownDictate() {
        cancelStopTimeout();
        dictating = false;
        stoppingDictate = false;
        lastPartial = "";
        if (recognizer != null) {
            try { recognizer.cancel(); } catch (RuntimeException ignored) {}
            try { recognizer.destroy(); } catch (RuntimeException ignored) {}
            recognizer = null;
        }
    }

    private static String firstResult(Bundle bundle) {
        if (bundle == null) return "";
        ArrayList<String> list = bundle.getStringArrayList(SpeechRecognizer.RESULTS_RECOGNITION);
        if (list == null) return "";
        for (String s : list) {
            if (s != null && !s.trim().isEmpty()) return s.trim();
        }
        return "";
    }

    private void beginDictate() {
        if (!SpeechRecognizer.isRecognitionAvailable(this)) {
            dictated(null, "Speech recognition unavailable on this device");
            return;
        }
        teardownDictate();
        dictating = true;
        stoppingDictate = false;
        lastPartial = "";
        try {
            recognizer = SpeechRecognizer.createSpeechRecognizer(this);
        } catch (RuntimeException e) {
            teardownDictate();
            dictated(null, "Could not start speech recognizer");
            return;
        }
        recognizer.setRecognitionListener(new RecognitionListener() {
            @Override public void onReadyForSpeech(Bundle params) {
                if (dictating && !stoppingDictate) dictateState(1);
            }
            @Override public void onBeginningOfSpeech() {}
            @Override public void onRmsChanged(float rmsdB) {}
            @Override public void onBufferReceived(byte[] buffer) {}
            @Override public void onEndOfSpeech() {
                if (dictating) {
                    stoppingDictate = true;
                    dictateState(2);
                }
            }
            @Override public void onPartialResults(Bundle partial) {
                String s = firstResult(partial);
                if (!s.isEmpty()) lastPartial = s;
            }
            @Override public void onResults(Bundle results) {
                if (!dictating) return;
                String s = firstResult(results);
                if (s.isEmpty()) s = lastPartial.trim();
                teardownDictate();
                if (!s.isEmpty()) dictated(s, null);
                else dictated(null, "No speech detected");
            }
            @Override public void onError(int error) {
                if (!dictating) return;
                String fallback = lastPartial.trim();
                teardownDictate();
                if (!fallback.isEmpty() && (error == SpeechRecognizer.ERROR_NO_MATCH
                        || error == SpeechRecognizer.ERROR_SPEECH_TIMEOUT
                        || error == SpeechRecognizer.ERROR_CLIENT)) {
                    dictated(fallback, null);
                    return;
                }
                String msg;
                switch (error) {
                    case SpeechRecognizer.ERROR_NO_MATCH:
                    case SpeechRecognizer.ERROR_SPEECH_TIMEOUT:
                        msg = "No speech detected";
                        break;
                    case SpeechRecognizer.ERROR_INSUFFICIENT_PERMISSIONS:
                        msg = "Microphone permission denied";
                        break;
                    case SpeechRecognizer.ERROR_AUDIO:
                        msg = "Microphone error";
                        break;
                    case SpeechRecognizer.ERROR_NETWORK:
                    case SpeechRecognizer.ERROR_NETWORK_TIMEOUT:
                        msg = "Speech recognition network error";
                        break;
                    case SpeechRecognizer.ERROR_RECOGNIZER_BUSY:
                        msg = "Speech recognizer busy — try again";
                        break;
                    case SpeechRecognizer.ERROR_LANGUAGE_NOT_SUPPORTED:
                    case SpeechRecognizer.ERROR_LANGUAGE_UNAVAILABLE:
                        msg = "Speech language unavailable";
                        break;
                    default:
                        msg = "Dictation failed (error " + error + ")";
                        break;
                }
                dictated(null, msg);
            }
            @Override public void onEvent(int eventType, Bundle params) {}
        });
        Intent intent = new Intent(RecognizerIntent.ACTION_RECOGNIZE_SPEECH);
        intent.putExtra(RecognizerIntent.EXTRA_LANGUAGE_MODEL, RecognizerIntent.LANGUAGE_MODEL_FREE_FORM);
        intent.putExtra(RecognizerIntent.EXTRA_PARTIAL_RESULTS, true);
        intent.putExtra(RecognizerIntent.EXTRA_CALLING_PACKAGE, getPackageName());
        intent.putExtra(RecognizerIntent.EXTRA_MAX_RESULTS, 1);
        intent.putExtra(RecognizerIntent.EXTRA_SPEECH_INPUT_COMPLETE_SILENCE_LENGTH_MILLIS, 3500L);
        intent.putExtra(RecognizerIntent.EXTRA_SPEECH_INPUT_POSSIBLY_COMPLETE_SILENCE_LENGTH_MILLIS, 3500L);
        try {
            recognizer.startListening(intent);
            dictateState(1);
        } catch (RuntimeException e) {
            teardownDictate();
            dictated(null, "Could not start microphone");
        }
    }

    private static volatile boolean crashLogInstalled;

    private void installCrashLog() {
        if (crashLogInstalled) return;
        crashLogInstalled = true;
        final File logFile = new File(getFilesDir(), "stderr.log");
        final Thread.UncaughtExceptionHandler prev = Thread.getDefaultUncaughtExceptionHandler();
        Thread.setDefaultUncaughtExceptionHandler((th, t) -> {
            try {
                java.io.StringWriter sw = new java.io.StringWriter();
                t.printStackTrace(new java.io.PrintWriter(sw));
                String msg = "uncaught exception on thread " + (th != null ? th.getName() : "?") + ":\n" + sw;
                android.util.Log.e("grail", msg);
                try (FileOutputStream out = new FileOutputStream(logFile, true)) {
                    out.write(msg.getBytes(java.nio.charset.StandardCharsets.UTF_8));
                }
            } catch (Throwable ignored) {}
            if (prev != null) prev.uncaughtException(th, t);
        });
    }

    private static final class Field extends View {
        private Connection connection;

        Field(Context context) {
            super(context);
            setFocusable(true);
            setFocusableInTouchMode(true);
        }

        void forget() {
            if (connection == null || connection.sent.isEmpty()) return;
            connection = null;
            InputMethodManager imm = getContext().getSystemService(InputMethodManager.class);
            if (imm != null) imm.restartInput(this);
        }

        @Override
        public boolean onCheckIsTextEditor() {
            return true;
        }

        @Override
        public InputConnection onCreateInputConnection(EditorInfo info) {
            info.inputType = InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_FLAG_MULTI_LINE
                    | InputType.TYPE_TEXT_FLAG_CAP_SENTENCES | InputType.TYPE_TEXT_FLAG_AUTO_CORRECT;
            info.imeOptions = EditorInfo.IME_FLAG_NO_FULLSCREEN | EditorInfo.IME_FLAG_NO_EXTRACT_UI
                    | EditorInfo.IME_ACTION_SEND;
            info.initialSelStart = 0;
            info.initialSelEnd = 0;
            connection = Build.VERSION.SDK_INT >= 34 ? new Connection34(this) : new Connection(this);
            return connection;
        }
    }

    private static class Connection extends BaseInputConnection {
        String sent = "";
        protected final Field field;
        private int batch;

        Connection(Field view) {
            super(view, true);
            field = view;
        }

        protected boolean sync(boolean result) {
            if (field.connection != this) return false;
            if (batch > 0) return result;
            Editable text = getEditable();
            if (text == null) return result;
            String now = text.toString();
            int same = 0, most = Math.min(now.length(), sent.length());
            while (same < most && now.charAt(same) == sent.charAt(same)) same++;
            if (same > 0 && Character.isHighSurrogate(now.charAt(same - 1))) same--;
            int back = sent.codePointCount(same, sent.length());
            String add = now.substring(same);
            sent = now;
            if (back > 0 || !add.isEmpty()) edit(back, add);
            return result;
        }

        @Override
        public boolean beginBatchEdit() {
            if (field.connection != this) return false;
            batch++;
            return true;
        }

        @Override
        public boolean endBatchEdit() {
            if (field.connection != this) return false;
            if (batch > 0) batch--;
            try {
                sync(true);
            } catch (RuntimeException e) {
                field.post(field::forget);
            }
            return batch > 0;
        }

        @Override
        public boolean commitText(CharSequence text, int caret) {
            if (field.connection != this) return false;
            try {
                return sync(super.commitText(text != null ? text : "", caret));
            } catch (RuntimeException e) {
                field.post(field::forget);
                return false;
            }
        }

        @Override
        public boolean setComposingText(CharSequence text, int caret) {
            if (field.connection != this) return false;
            try {
                return sync(super.setComposingText(text != null ? text : "", caret));
            } catch (RuntimeException e) {
                field.post(field::forget);
                return false;
            }
        }

        @Override
        public boolean setComposingRegion(int start, int end) {
            if (field.connection != this) return false;
            try {
                return sync(super.setComposingRegion(start, end));
            } catch (RuntimeException e) {
                field.post(field::forget);
                return false;
            }
        }

        @Override
        public boolean finishComposingText() {
            if (field.connection != this) return false;
            try {
                return sync(super.finishComposingText());
            } catch (RuntimeException e) {
                field.post(field::forget);
                return false;
            }
        }

        @Override
        public boolean commitCorrection(android.view.inputmethod.CorrectionInfo info) {
            if (field.connection != this) return false;
            try {
                return sync(super.commitCorrection(info));
            } catch (RuntimeException e) {
                field.post(field::forget);
                return false;
            }
        }

        @Override
        public boolean deleteSurroundingText(int before, int after) {
            if (field.connection != this) return false;
            try {
                Editable text = getEditable();
                if (text == null || text.length() == 0) { // text from before the field's memory
                    int n = Math.min(Math.max(before, 0), 256);
                    if (n > 0) edit(n, "");
                    return true;
                }
                return sync(super.deleteSurroundingText(Math.max(before, 0), Math.max(after, 0)));
            } catch (RuntimeException e) {
                field.post(field::forget);
                return false;
            }
        }

        @Override
        public boolean deleteSurroundingTextInCodePoints(int before, int after) {
            if (field.connection != this) return false;
            try {
                Editable text = getEditable();
                if (text == null || text.length() == 0) return deleteSurroundingText(before, after);
                return sync(super.deleteSurroundingTextInCodePoints(Math.max(before, 0), Math.max(after, 0)));
            } catch (RuntimeException e) {
                field.post(field::forget);
                return false;
            }
        }

        @Override
        public boolean sendKeyEvent(KeyEvent event) {
            if (event == null || field.connection != this) return false;
            if (event.getAction() != KeyEvent.ACTION_DOWN) return true;
            int code = event.getKeyCode();
            if (code == KeyEvent.KEYCODE_DEL) return deleteSurroundingText(1, 0);
            int c = event.getUnicodeChar();
            if (code != KeyEvent.KEYCODE_ENTER && c > 0
                    && (c & android.view.KeyCharacterMap.COMBINING_ACCENT) == 0
                    && Character.isValidCodePoint(c)) {
                return commitText(new String(Character.toChars(c)), 1);
            }
            return press(code);
        }

        @Override
        public boolean performEditorAction(int action) {
            if (field.connection != this) return false;
            return press(KeyEvent.KEYCODE_ENTER);
        }

        /** A key the UI acts on may change its text: start afresh. */
        private boolean press(int code) {
            key(code);
            field.post(field::forget);
            return true;
        }
    }

    private static final class Connection34 extends Connection {
        Connection34(Field view) {
            super(view);
        }

        @Override
        public boolean replaceText(int start, int end, CharSequence text, int newCursorPosition,
                android.view.inputmethod.TextAttribute textAttribute) {
            if (field.connection != this) return false;
            try {
                return sync(super.replaceText(start, end, text != null ? text : "", newCursorPosition, textAttribute));
            } catch (RuntimeException e) {
                field.post(field::forget);
                return false;
            }
        }
    }
}

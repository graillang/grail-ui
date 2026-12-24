package ml.grail.ui;

import android.app.NativeActivity;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ActivityInfo;
import android.content.pm.PackageManager;
import android.os.Bundle;
import android.text.Editable;
import android.text.InputType;
import android.view.KeyEvent;
import android.view.View;
import android.view.ViewGroup;
import android.view.inputmethod.BaseInputConnection;
import android.view.inputmethod.EditorInfo;
import android.view.inputmethod.InputConnection;
import android.view.inputmethod.InputMethodManager;

/**
 * A native activity with a text field for the keyboard: autocorrection, gestures, voice and
 * composing scripts need an InputConnection, which NativeActivity lacks. The field is invisible.
 * It keeps the text typed since the caret last moved, and each change reaches the UI as the
 * backspaces and text that make the same edit at its caret (grail_android.c).
 */
public class GrailActivity extends NativeActivity {
    private Field field;

    private static native void edit(int backspaces, String text);

    private static native void key(int code);

    private static native void link();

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
        field = new Field(this);
        addContentView(field, new ViewGroup.LayoutParams(1, 1));
    }

    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        setIntent(intent);
        link(); // it arrived while the app is open, which may change no focus
    }

    /** Called by native code: shows or hides the keyboard. */
    public void typing(boolean on) {
        runOnUiThread(() -> {
            InputMethodManager keyboard = getSystemService(InputMethodManager.class);
            if (on) {
                field.forget();
                field.requestFocus();
                keyboard.showSoftInput(field, 0);
            } else {
                keyboard.hideSoftInputFromWindow(field.getWindowToken(), 0);
            }
        });
    }

    /** Called by native code when the caret moved or the text changed other than by typing. */
    public void forget() {
        runOnUiThread(() -> field.forget());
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
            getContext().getSystemService(InputMethodManager.class).restartInput(this);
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
            connection = new Connection(this);
            return connection;
        }
    }

    private static final class Connection extends BaseInputConnection {
        String sent = "";
        private final Field field;
        private int batch;

        Connection(Field view) {
            super(view, true);
            field = view;
        }

        private boolean sync(boolean result) {
            if (batch > 0) return result;
            Editable text = getEditable();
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
            batch++;
            return true;
        }

        @Override
        public boolean endBatchEdit() {
            if (batch > 0) batch--;
            sync(true);
            return batch > 0;
        }

        @Override
        public boolean commitText(CharSequence text, int caret) {
            return sync(super.commitText(text, caret));
        }

        @Override
        public boolean setComposingText(CharSequence text, int caret) {
            return sync(super.setComposingText(text, caret));
        }

        @Override
        public boolean deleteSurroundingText(int before, int after) {
            if (getEditable().length() == 0) { // text from before the field's memory
                for (int i = 0; i < before; i++) edit(1, "");
                return true;
            }
            return sync(super.deleteSurroundingText(before, after));
        }

        @Override
        public boolean deleteSurroundingTextInCodePoints(int before, int after) {
            if (getEditable().length() == 0) return deleteSurroundingText(before, after);
            return sync(super.deleteSurroundingTextInCodePoints(before, after));
        }

        @Override
        public boolean sendKeyEvent(KeyEvent event) {
            if (event.getAction() != KeyEvent.ACTION_DOWN) return true;
            int code = event.getKeyCode();
            if (code == KeyEvent.KEYCODE_DEL) return deleteSurroundingText(1, 0);
            int c = event.getUnicodeChar();
            if (code != KeyEvent.KEYCODE_ENTER && c != 0) return commitText(new String(Character.toChars(c)), 1);
            return press(code);
        }

        @Override
        public boolean performEditorAction(int action) {
            return press(KeyEvent.KEYCODE_ENTER);
        }

        /** A key the UI acts on may change its text: start afresh. */
        private boolean press(int code) {
            key(code);
            field.post(field::forget);
            return true;
        }
    }
}

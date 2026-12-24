package com.annibale.waffle.switchios;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.res.Configuration;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.ScrollView;
import android.widget.TextView;

import java.io.BufferedReader;
import java.io.IOException;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.nio.charset.StandardCharsets;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.TimeUnit;

/**
 * OnePlus 12 (waffle) ColorOS -> iOS 26 (Slot A) KernelSU Dual-Boot Switcher.
 *
 * Safety guarantees:
 *  - Verifies bootctl availability (/system/bin/bootctl, /vendor/bin/bootctl, /vendor/bin/hw/qbootctl)
 *  - Verifies Slot 0 (Slot A) is marked bootable via `bootctl is-slot-bootable 0` BEFORE switching
 *  - Checks `bootctl set-active-boot-slot 0` exit code == 0 and verifies active slot before reboot
 *  - Never reboots on su denial or bootctl failure; displays exact exit code and stderr
 */
public final class MainActivity extends Activity {

    private static final String SWITCH_SCRIPT =
        "set -u\n" +
        "BOOTCTL=\"\"\n" +
        "for cand in /system/bin/bootctl /vendor/bin/bootctl /vendor/bin/hw/qbootctl; do\n" +
        "    if [ -x \"$cand\" ]; then\n" +
        "        BOOTCTL=\"$cand\"\n" +
        "        break\n" +
        "    fi\n" +
        "done\n" +
        "if [ -z \"$BOOTCTL\" ]; then\n" +
        "    BOOTCTL=\"$(command -v bootctl 2>/dev/null || true)\"\n" +
        "fi\n" +
        "if [ -n \"$BOOTCTL\" ]; then\n" +
        "    CUR_OUT=\"$(\"$BOOTCTL\" get-current-slot 2>&1)\"\n" +
        "    CUR_RC=$?\n" +
        "    if [ \"$CUR_RC\" -ne 0 ]; then\n" +
        "        echo \"bootctl get-current-slot failed (rc=$CUR_RC): $CUR_OUT\" >&2\n" +
        "        exit \"$CUR_RC\"\n" +
        "    fi\n" +
        "    BOOTABLE_OUT=\"$(\"$BOOTCTL\" is-slot-bootable 0 2>&1)\"\n" +
        "    BOOTABLE_RC=$?\n" +
        "    if [ \"$BOOTABLE_RC\" -ne 0 ]; then\n" +
        "        echo \"Slot 0 (Slot A) is not bootable (rc=$BOOTABLE_RC): $BOOTABLE_OUT\" >&2\n" +
        "        exit 21\n" +
        "    fi\n" +
        "    SET_OUT=\"$(\"$BOOTCTL\" set-active-boot-slot 0 2>&1)\"\n" +
        "    SET_RC=$?\n" +
        "    if [ \"$SET_RC\" -ne 0 ]; then\n" +
        "        echo \"bootctl set-active-boot-slot 0 failed (rc=$SET_RC): $SET_OUT\" >&2\n" +
        "        exit \"$SET_RC\"\n" +
        "    fi\n" +
        "    if ACTIVE_OUT=\"$(\"$BOOTCTL\" get-active-boot-slot 2>&1)\"; then\n" +
        "        case \"$ACTIVE_OUT\" in\n" +
        "            0|0[[:space:]]*|*' 0'|*'slot 0'*)\n" +
        "                ;;\n" +
        "            *)\n" +
        "                echo \"Unexpected active slot after switch: $ACTIVE_OUT\" >&2\n" +
        "                exit 22\n" +
        "                ;;\n" +
        "        esac\n" +
        "    fi\n" +
        "else\n" +
        "    # ColorOS (OnePlus 12) exposes AOSP AIDL android.hardware.boot.IBootControl/default (V1 NDK):\n" +
        "    # tx 1=getActiveBootSlot, 5=getSuffix(slot), 6=isSlotBootable(slot), 9=setActiveBootSlot(slot)\n" +
        "    SVC=/system/bin/service\n" +
        "    HAL=android.hardware.boot.IBootControl/default\n" +
        "    if [ ! -x \"$SVC\" ]; then\n" +
        "        echo 'Neither bootctl nor /system/bin/service found' >&2\n" +
        "        exit 127\n" +
        "    fi\n" +
        "    SUF_OUT=\"$(\"$SVC\" call \"$HAL\" 5 i32 0 2>&1)\"\n" +
        "    case \"$SUF_OUT\" in\n" +
        "        *'0061005f'*)\n" +
        "            ;;\n" +
        "        *)\n" +
        "            echo \"IBootControl getSuffix(0) did not return _a: $SUF_OUT\" >&2\n" +
        "            exit 20\n" +
        "            ;;\n" +
        "    esac\n" +
        "    BOOTABLE_OUT=\"$(\"$SVC\" call \"$HAL\" 6 i32 0 2>&1)\"\n" +
        "    case \"$BOOTABLE_OUT\" in\n" +
        "        *'00000000 00000001'*)\n" +
        "            ;;\n" +
        "        *)\n" +
        "            echo \"Slot 0 (Slot A) is not bootable via IBootControl: $BOOTABLE_OUT\" >&2\n" +
        "            exit 21\n" +
        "            ;;\n" +
        "    esac\n" +
        "    SET_OUT=\"$(\"$SVC\" call \"$HAL\" 9 i32 0 2>&1)\"\n" +
        "    SET_RC=$?\n" +
        "    case \"$SET_OUT\" in\n" +
        "        *'00000000'*)\n" +
        "            ;;\n" +
        "        *)\n" +
        "            echo \"IBootControl setActiveBootSlot(0) failed (rc=$SET_RC): $SET_OUT\" >&2\n" +
        "            exit 22\n" +
        "            ;;\n" +
        "    esac\n" +
        "    ACTIVE_OUT=\"$(\"$SVC\" call \"$HAL\" 1 2>&1)\"\n" +
        "    case \"$ACTIVE_OUT\" in\n" +
        "        *'00000000 00000000'*)\n" +
        "            ;;\n" +
        "        *)\n" +
        "            echo \"IBootControl getActiveBootSlot() did not become 0: $ACTIVE_OUT\" >&2\n" +
        "            exit 23\n" +
        "            ;;\n" +
        "    esac\n" +
        "fi\n" +
        "sync\n" +
        "sleep 1\n" +
        "sync\n" +
        "if command -v svc >/dev/null 2>&1; then\n" +
        "    svc power reboot || /system/bin/reboot\n" +
        "else\n" +
        "    /system/bin/reboot\n" +
        "fi\n";

    private final ExecutorService executor = Executors.newSingleThreadExecutor();
    private final Handler mainHandler = new Handler(Looper.getMainLooper());

    private TextView currentSlotValueView;
    private Button switchButton;
    private ProgressBar progressBar;
    private TextView statusView;
    private boolean switching;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        configureSystemBars();
        setContentView(buildContentView());
        refreshCurrentSlotAsync();
    }

    @Override
    protected void onDestroy() {
        super.onDestroy();
        executor.shutdownNow();
    }

    private void configureSystemBars() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            boolean night = (getResources().getConfiguration().uiMode
                & Configuration.UI_MODE_NIGHT_MASK) == Configuration.UI_MODE_NIGHT_YES;
            WindowInsetsController ctrl = getWindow().getInsetsController();
            if (ctrl != null) {
                int mask = WindowInsetsController.APPEARANCE_LIGHT_STATUS_BARS
                    | WindowInsetsController.APPEARANCE_LIGHT_NAVIGATION_BARS;
                ctrl.setSystemBarsAppearance(night ? 0 : mask, mask);
            }
        }
    }

    private View buildContentView() {
        ScrollView scrollView = new ScrollView(this);
        scrollView.setFillViewport(true);
        scrollView.setBackgroundColor(getColor(R.color.bg_page));
        scrollView.setOnApplyWindowInsetsListener((v, insets) -> {
            android.graphics.Insets bars = insets.getInsets(WindowInsets.Type.systemBars());
            v.setPadding(bars.left, bars.top, bars.right, bars.bottom);
            return insets;
        });

        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setGravity(Gravity.CENTER_HORIZONTAL);
        root.setPadding(dp(20), dp(36), dp(20), dp(28));
        scrollView.addView(root, new ViewGroup.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        /* Badge pill */
        TextView badge = new TextView(this);
        badge.setText(R.string.badge_text);
        badge.setTextColor(getColor(R.color.accent_blue));
        badge.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13f);
        badge.setTypeface(Typeface.DEFAULT_BOLD);
        badge.setPadding(dp(14), dp(6), dp(14), dp(6));
        badge.setBackground(makeRoundedBg(getColor(R.color.bg_badge), dp(14)));
        root.addView(badge, wrapMargins(0, 0, 0, dp(14)));

        /* Title */
        TextView title = new TextView(this);
        title.setText(R.string.app_name);
        title.setTextColor(getColor(R.color.text_primary));
        title.setTextSize(TypedValue.COMPLEX_UNIT_SP, 28f);
        title.setTypeface(Typeface.DEFAULT_BOLD);
        title.setGravity(Gravity.CENTER);
        root.addView(title, wrapMargins(0, 0, 0, dp(8)));

        /* Subtitle */
        TextView subtitle = new TextView(this);
        subtitle.setText(R.string.subtitle_text);
        subtitle.setTextColor(getColor(R.color.text_secondary));
        subtitle.setTextSize(TypedValue.COMPLEX_UNIT_SP, 14f);
        subtitle.setGravity(Gravity.CENTER);
        root.addView(subtitle, matchWrapMargins(0, 0, 0, dp(24)));

        /* Main Card */
        LinearLayout card = new LinearLayout(this);
        card.setOrientation(LinearLayout.VERTICAL);
        card.setPadding(dp(18), dp(18), dp(18), dp(18));
        card.setBackground(makeRoundedBg(getColor(R.color.bg_card), dp(18)));
        card.setElevation(dp(2));

        currentSlotValueView = new TextView(this);
        currentSlotValueView.setText("读取中…");
        card.addView(makeSlotRow(getString(R.string.current_slot_label),
            currentSlotValueView, getColor(R.color.accent_green)));

        View divider = new View(this);
        divider.setBackgroundColor(getColor(R.color.divider));
        LinearLayout.LayoutParams divLp = new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, Math.max(1, dp(1)));
        divLp.setMargins(0, dp(14), 0, dp(14));
        card.addView(divider, divLp);

        TextView targetValue = new TextView(this);
        targetValue.setText(R.string.target_slot_value);
        card.addView(makeSlotRow(getString(R.string.target_slot_label),
            targetValue, getColor(R.color.accent_blue)));

        root.addView(card, matchWrapMargins(0, 0, 0, dp(16)));

        /* Safety Notice Card */
        LinearLayout safetyCard = new LinearLayout(this);
        safetyCard.setOrientation(LinearLayout.HORIZONTAL);
        safetyCard.setGravity(Gravity.CENTER_VERTICAL);
        safetyCard.setPadding(dp(14), dp(14), dp(14), dp(14));
        safetyCard.setBackground(makeRoundedBg(getColor(R.color.bg_safety), dp(14)));

        TextView safetyText = new TextView(this);
        safetyText.setText(R.string.safety_note);
        safetyText.setTextColor(getColor(R.color.text_primary));
        safetyText.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13.5f);
        safetyText.setLineSpacing(dp(2), 1.0f);
        safetyCard.addView(safetyText, new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        root.addView(safetyCard, matchWrapMargins(0, 0, 0, dp(24)));

        /* Action Button */
        switchButton = new Button(this);
        switchButton.setAllCaps(false);
        switchButton.setText(R.string.action_switch);
        switchButton.setTextColor(0xFFFFFFFF);
        switchButton.setTextSize(TypedValue.COMPLEX_UNIT_SP, 16.5f);
        switchButton.setTypeface(Typeface.DEFAULT_BOLD);
        switchButton.setBackground(makeRoundedBg(getColor(R.color.accent_blue), dp(16)));
        switchButton.setPadding(dp(16), dp(16), dp(16), dp(16));
        switchButton.setMinimumHeight(dp(54));
        switchButton.setOnClickListener(v -> showConfirmationDialog());
        root.addView(switchButton, matchWrapMargins(0, 0, 0, dp(16)));

        /* Progress + Status */
        LinearLayout progressRow = new LinearLayout(this);
        progressRow.setOrientation(LinearLayout.HORIZONTAL);
        progressRow.setGravity(Gravity.CENTER);

        progressBar = new ProgressBar(this, null, android.R.attr.progressBarStyleSmall);
        progressBar.setVisibility(View.GONE);
        LinearLayout.LayoutParams pbLp = new LinearLayout.LayoutParams(dp(18), dp(18));
        pbLp.setMarginEnd(dp(8));
        progressRow.addView(progressBar, pbLp);

        statusView = new TextView(this);
        statusView.setTextColor(getColor(R.color.text_secondary));
        statusView.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13f);
        statusView.setGravity(Gravity.CENTER);
        progressRow.addView(statusView);

        root.addView(progressRow, matchWrapMargins(0, 0, 0, 0));
        return scrollView;
    }

    private LinearLayout makeSlotRow(String labelText, TextView valueView, int dotColor) {
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER_VERTICAL);

        View dot = new View(this);
        dot.setBackground(makeRoundedBg(dotColor, dp(5)));
        LinearLayout.LayoutParams dotLp = new LinearLayout.LayoutParams(dp(10), dp(10));
        dotLp.setMarginEnd(dp(10));
        row.addView(dot, dotLp);

        TextView label = new TextView(this);
        label.setText(labelText);
        label.setTextColor(getColor(R.color.text_secondary));
        label.setTextSize(TypedValue.COMPLEX_UNIT_SP, 15f);
        row.addView(label, new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        valueView.setTextColor(getColor(R.color.text_primary));
        valueView.setTextSize(TypedValue.COMPLEX_UNIT_SP, 15.5f);
        valueView.setTypeface(Typeface.DEFAULT_BOLD);
        valueView.setGravity(Gravity.END);
        LinearLayout.LayoutParams valLp = new LinearLayout.LayoutParams(
            0, ViewGroup.LayoutParams.WRAP_CONTENT, 1.0f);
        valLp.setMarginStart(dp(12));
        row.addView(valueView, valLp);

        return row;
    }

    private void refreshCurrentSlotAsync() {
        executor.execute(() -> {
            String suffix = readBootSlotSuffix();
            String display;
            if ("_b".equals(suffix)) {
                display = "ColorOS (Slot B · _b)";
            } else if ("_a".equals(suffix)) {
                display = "Slot A (_a)";
            } else if (suffix.isEmpty()) {
                display = "未知 (无法读取 ro.boot.slot_suffix)";
            } else {
                display = "Slot (" + suffix + ")";
            }
            mainHandler.post(() -> {
                if (isFinishing() || isDestroyed()) {
                    return;
                }
                currentSlotValueView.setText(display);
            });
        });
    }

    private String readBootSlotSuffix() {
        try {
            Process proc = new ProcessBuilder("/system/bin/getprop", "ro.boot.slot_suffix").start();
            boolean finished = proc.waitFor(3, TimeUnit.SECONDS);
            if (finished && proc.exitValue() == 0) {
                String out = readAll(proc.getInputStream()).trim();
                if (!out.isEmpty()) {
                    return out;
                }
            }
            proc.destroyForcibly();
        } catch (Exception ignored) {
            // Fall through to SystemProperties reflection fallback
        }
        try {
            Class<?> sp = Class.forName("android.os.SystemProperties");
            Object val = sp.getMethod("get", String.class, String.class)
                .invoke(null, "ro.boot.slot_suffix", "");
            return val != null ? val.toString().trim() : "";
        } catch (Exception ignored) {
            return "";
        }
    }

    private void showConfirmationDialog() {
        if (switching || isFinishing() || isDestroyed()) {
            return;
        }
        new AlertDialog.Builder(this)
            .setTitle(R.string.confirm_title)
            .setMessage(R.string.confirm_message)
            .setNegativeButton(R.string.confirm_cancel, null)
            .setPositiveButton(R.string.confirm_ok, (dialog, which) -> performSwitchToIOS())
            .show();
    }

    private void performSwitchToIOS() {
        switching = true;
        switchButton.setEnabled(false);
        switchButton.setAlpha(0.55f);
        progressBar.setVisibility(View.VISIBLE);
        statusView.setText(R.string.status_switching);

        executor.execute(() -> {
            CommandResult result = runRootCommand(SWITCH_SCRIPT);
            mainHandler.post(() -> {
                if (isFinishing() || isDestroyed()) {
                    return;
                }
                if (result.exitCode == 0) {
                    /* Phone is rebooting into iOS: keep switchButton disabled and progress active. */
                    statusView.setText(R.string.status_rebooting);
                } else {
                    switching = false;
                    switchButton.setEnabled(true);
                    switchButton.setAlpha(1.0f);
                    progressBar.setVisibility(View.GONE);
                    statusView.setText("");
                    StringBuilder msg = new StringBuilder();
                    msg.append("退出码: ").append(result.exitCode);
                    if (!result.stderr.isEmpty()) {
                        msg.append("\n\nstderr:\n").append(result.stderr);
                    }
                    if (!result.stdout.isEmpty()) {
                        msg.append("\n\nstdout:\n").append(result.stdout);
                    }
                    if (result.exitCode == 126 || result.exitCode == 13 || result.exitCode == 1) {
                        msg.append("\n\n请确认已在 KernelSU 管理器中授予“切换 iOS”超级用户权限。");
                    }
                    new AlertDialog.Builder(MainActivity.this)
                        .setTitle(R.string.error_title)
                        .setMessage(msg.toString())
                        .setPositiveButton(R.string.error_ok, null)
                        .show();
                }
            });
        });
    }

    private CommandResult runRootCommand(String script) {
        String[] suCandidates = { "/system/bin/su", "/vendor/bin/su", "su" };
        IOException lastIo = null;
        for (String suBin : suCandidates) {
            try {
                Process proc = new ProcessBuilder(suBin, "-c", script).start();
                StringBuilder outBuf = new StringBuilder();
                StringBuilder errBuf = new StringBuilder();
                Thread outReader = new Thread(() -> appendStream(proc.getInputStream(), outBuf));
                Thread errReader = new Thread(() -> appendStream(proc.getErrorStream(), errBuf));
                outReader.start();
                errReader.start();

                boolean finished = proc.waitFor(15, TimeUnit.SECONDS);
                if (!finished) {
                    proc.destroyForcibly();
                    outReader.join(500);
                    errReader.join(500);
                    return new CommandResult(-2, outBuf.toString().trim(),
                        "Root command timed out after 15s.\n" + errBuf.toString().trim());
                }
                outReader.join(1000);
                errReader.join(1000);
                return new CommandResult(proc.exitValue(), outBuf.toString().trim(), errBuf.toString().trim());
            } catch (IOException e) {
                lastIo = e;
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
                return new CommandResult(-3, "", "Interrupted while waiting for su.");
            }
        }
        String err = lastIo != null ? lastIo.getMessage() : "su binary not found";
        return new CommandResult(127, "", "Unable to execute KernelSU su: " + err);
    }

    private static void appendStream(InputStream in, StringBuilder dst) {
        try (BufferedReader br = new BufferedReader(new InputStreamReader(in, StandardCharsets.UTF_8))) {
            String line;
            while ((line = br.readLine()) != null) {
                if (dst.length() > 0) {
                    dst.append('\n');
                }
                dst.append(line);
            }
        } catch (IOException ignored) {
        }
    }

    private static String readAll(InputStream in) {
        StringBuilder sb = new StringBuilder();
        appendStream(in, sb);
        return sb.toString();
    }

    private GradientDrawable makeRoundedBg(int color, int radiusPx) {
        GradientDrawable d = new GradientDrawable();
        d.setShape(GradientDrawable.RECTANGLE);
        d.setColor(color);
        d.setCornerRadius(radiusPx);
        return d;
    }

    private LinearLayout.LayoutParams wrapMargins(int l, int t, int r, int b) {
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.setMargins(l, t, r, b);
        return lp;
    }

    private LinearLayout.LayoutParams matchWrapMargins(int l, int t, int r, int b) {
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.setMargins(l, t, r, b);
        return lp;
    }

    private int dp(int value) {
        return Math.round(TypedValue.applyDimension(
            TypedValue.COMPLEX_UNIT_DIP, value, getResources().getDisplayMetrics()));
    }

    private static final class CommandResult {
        final int exitCode;
        final String stdout;
        final String stderr;

        CommandResult(int exitCode, String stdout, String stderr) {
            this.exitCode = exitCode;
            this.stdout = stdout;
            this.stderr = stderr;
        }
    }
}

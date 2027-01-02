package com.libertyrecomp;

import java.util.ArrayList;
import java.util.List;
import java.util.Locale;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

/**
 * Tells a new player whether the game will run on their phone, before they
 * install it. The rules are the README's device requirements.
 *
 * <p>Plain Java with no Android classes, so it can be tested on a PC; the
 * launcher reads the phone's parts and passes them in.</p>
 */
final class DeviceCheck {

    /** Verdicts, worst last. */
    static final int GOOD = 0;
    static final int LIMITED = 1;
    static final int NO = 2;

    static final class Line {
        final int level;
        final String text;

        Line(int level, String text) {
            this.level = level;
            this.text = text;
        }
    }

    static final class Result {
        /** The worst of the phone's parts; free storage is not one of them. */
        int level = GOOD;
        String headline;
        final List<Line> lines = new ArrayList<>();

        private void part(int lineLevel, String text) {
            lines.add(new Line(lineLevel, text));
            level = Math.max(level, lineLevel);
        }
    }

    /** What the launcher could read; null or 0 where it could not. */
    static final class Phone {
        /** OpenGL renderer name, such as "Mali-G57 MC2" or "Adreno (TM) 650". */
        String gpu;
        /** The GPU is driven through Qualcomm's kernel driver. */
        boolean adreno;
        /** Android reports Vulkan 1.2 or newer. */
        boolean vulkan12;
        long ramBytes;
        /** The processor's feature list from /proc/cpuinfo. */
        String cpuFeatures;
        long freeBytes;
        boolean installed;
    }

    private static final Pattern ADRENO_MODEL =
            Pattern.compile("Adreno[^0-9]*([0-9]{3})", Pattern.CASE_INSENSITIVE);

    static Result evaluate(Phone phone) {
        Result result = new Result();
        checkGraphics(phone, result);
        checkProcessor(phone, result);
        checkMemory(phone, result);
        boolean lowStorage = false;
        // About 15 GB while installing: the disc image and the installed game.
        if (!phone.installed && phone.freeBytes > 0) {
            lowStorage = phone.freeBytes < 15_000_000_000L;
            result.lines.add(new Line(lowStorage ? LIMITED : GOOD,
                    String.format(Locale.ROOT, "Free storage: %.0f GB. ", phone.freeBytes / 1e9)
                            + (lowStorage
                            ? "Installing needs about 15 GB free (less if the disc image is "
                                    + "already on the phone). Free up space first."
                            : "Enough to install.")));
        }
        if (result.level == NO) {
            result.headline = "Not supported: the game will not run well or at all on this phone.";
        } else if (result.level == LIMITED) {
            result.headline = "Should run, with limits. Do not expect full speed.";
        } else {
            result.headline = "Your phone is supported.";
        }
        if (lowStorage && result.level != NO) result.headline += " Free up storage first.";
        return result;
    }

    private static void checkGraphics(Phone phone, Result result) {
        String name = phone.gpu == null ? "" : phone.gpu;
        String lower = name.toLowerCase(Locale.ROOT);
        String label = "Graphics chip: " + (name.isEmpty() ? "unknown" : name) + ". ";
        if (phone.adreno || lower.contains("adreno")) {
            Matcher matcher = ADRENO_MODEL.matcher(name);
            int model = matcher.find() ? Integer.parseInt(matcher.group(1)) : 0;
            if (model == 0) {
                result.part(LIMITED, label + "Snapdragon graphics, model not readable.");
            } else if (model < 600) {
                result.part(NO, label + "Too old: the game needs Adreno 600 or newer.");
            } else if (model >= 800) {
                result.part(LIMITED, label + "Experimental: import a newer Turnip driver with "
                        + "\"Import driver\".");
            } else if (model < 630) {
                result.part(LIMITED, label + "Should start, but is far too slow for smooth play.");
            } else {
                result.part(GOOD, label + "The graphics family the game was made for.");
            }
        } else if (lower.contains("mali") || lower.contains("immortalis")) {
            if (phone.vulkan12) {
                result.part(LIMITED, label + "Mali support is experimental. Expect lower frame "
                        + "rates; the \"Faster\" setup in Settings helps.");
            } else {
                result.part(NO, label + "Its driver is too old: the game needs Vulkan 1.2.");
            }
        } else if (name.isEmpty()) {
            result.part(LIMITED, label + "Could not be checked. Only Adreno and Mali work.");
        } else {
            result.part(NO, label + "Only Adreno (Snapdragon) and Mali graphics work.");
        }
    }

    private static void checkProcessor(Phone phone, Result result) {
        if (phone.cpuFeatures == null || phone.cpuFeatures.isEmpty()) {
            result.part(LIMITED, "Processor: could not be checked.");
        } else if ((" " + phone.cpuFeatures + " ").contains(" atomics ")) {
            result.part(GOOD, "Processor: has what the game needs.");
        } else {
            result.part(NO, "Processor: too old (ARMv8.0). The game crashes at start on it.");
        }
    }

    private static void checkMemory(Phone phone, Result result) {
        if (phone.ramBytes <= 0) {
            result.part(LIMITED, "Memory (RAM): could not be checked.");
            return;
        }
        // Phones report somewhat less than the size on the box.
        String size = String.format(Locale.ROOT, "Memory (RAM): %.1f GB. ", phone.ramBytes / 1e9);
        if (phone.ramBytes >= 7_000_000_000L) {
            result.part(GOOD, size + "Enough.");
        } else if (phone.ramBytes >= 5_000_000_000L) {
            result.part(LIMITED, size + "6 GB phones are untested; close other apps first.");
        } else {
            result.part(NO, size + "Not enough: 8 GB is recommended, 6 GB at least.");
        }
    }

    private DeviceCheck() {}
}

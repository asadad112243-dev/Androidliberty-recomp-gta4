package com.libertyrecomp;

import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

/**
 * Brings a player's args.txt up to date with the profile shipped in a newer APK.
 *
 * <p>args.txt is written once, on the first launch, so without this a new
 * default never reaches an existing install. The app keeps a copy of the
 * profile it last applied (args.defaults.txt), which tells an untouched default
 * from the player's own choice:</p>
 * <ul>
 *   <li>a line still equal to the old default follows the new default, or goes
 *       when the new profile dropped the setting;</li>
 *   <li>an edited value stays;</li>
 *   <li>a line the player deleted or commented out stays off;</li>
 *   <li>a setting new to the profile is added at the end.</li>
 * </ul>
 *
 * <p>For installs older than that copy, a missing line may be one the player
 * deleted (to hand a setting to the Display menu), so only the settings in
 * {@link #LATER_ADDITIONS} are added and only {@link #FORMER_DEFAULTS} change.</p>
 *
 * <p>Plain Java with no Android classes, so it can be tested on a PC.</p>
 */
final class ProfileMerge {

    /** Lines an earlier APK shipped with a different value than today's profile. */
    private static final String[] FORMER_DEFAULTS = {"--gta4_thread_pinning=2"};

    /**
     * Settings added to the profile after its first releases, none of them one
     * the player is told to delete.
     */
    private static final List<String> LATER_ADDITIONS = java.util.Arrays.asList(
            "--gta4_native_msaa", "--audio_maxqframes", "--android_display_hz");

    private static final String ADDED_HEADER = "# Added by an app update:";

    private ProfileMerge() {
    }

    /**
     * @param shipped  the profile in this APK
     * @param previous the profile applied before, or null if none was kept
     * @param user     args.txt as it is
     * @return the new args.txt; equal to {@code user} when nothing changes
     */
    static List<String> merge(List<String> shipped, List<String> previous, List<String> user) {
        Map<String, String> now = settings(shipped);
        Map<String, String> before = previous == null ? null : settings(previous);
        List<String> result = new ArrayList<>(user);

        // Settings the player already has. The last line of a key is the one in effect.
        Map<String, Integer> active = new LinkedHashMap<>();
        for (int i = 0; i < result.size(); ++i) {
            String line = clean(result.get(i));
            if (line.startsWith("--")) active.put(key(line), i);
        }
        List<Integer> dropped = new ArrayList<>();
        for (Map.Entry<String, Integer> entry : active.entrySet()) {
            String line = clean(result.get(entry.getValue()));
            String replacement = now.get(entry.getKey());
            if (before != null) {
                if (!line.equals(before.get(entry.getKey()))) continue;  // the player's own
                if (replacement == null) {
                    dropped.add(entry.getValue());
                } else if (!line.equals(replacement)) {
                    result.set(entry.getValue(), replacement);
                }
            } else if (replacement != null && isFormerDefault(line)) {
                result.set(entry.getValue(), replacement);
            }
        }

        List<String> added = new ArrayList<>();
        for (Map.Entry<String, String> entry : now.entrySet()) {
            String name = entry.getKey();
            if (active.containsKey(name) || isCommentedOut(user, name)) continue;
            // Known before and not there now: the player removed it.
            if (before != null ? before.containsKey(name) : !LATER_ADDITIONS.contains(name)) continue;
            added.add(entry.getValue());
        }

        // From the end, so the indexes still hold.
        dropped.sort(java.util.Collections.reverseOrder());
        for (int index : dropped) result.remove(index);
        if (!added.isEmpty()) {
            if (!result.contains(ADDED_HEADER)) result.add(ADDED_HEADER);
            result.addAll(added);
        }
        return result;
    }

    /** The settings lines of a profile, by name, in file order. */
    private static Map<String, String> settings(List<String> lines) {
        Map<String, String> settings = new LinkedHashMap<>();
        for (String raw : lines) {
            String line = clean(raw);
            if (line.startsWith("--")) settings.put(key(line), line);
        }
        return settings;
    }

    private static String clean(String line) {
        return line.replace("\uFEFF", "").trim();
    }

    private static String key(String line) {
        int equals = line.indexOf('=');
        return equals < 0 ? line : line.substring(0, equals);
    }

    private static boolean isCommentedOut(List<String> lines, String name) {
        for (String raw : lines) {
            String line = clean(raw);
            if (!line.startsWith("#")) continue;
            line = line.replaceFirst("^[#\\s]+", "");
            if (line.startsWith("--") && key(line).trim().equals(name)) return true;
        }
        return false;
    }

    private static boolean isFormerDefault(String line) {
        for (String former : FORMER_DEFAULTS) {
            if (former.equals(line)) return true;
        }
        return false;
    }
}

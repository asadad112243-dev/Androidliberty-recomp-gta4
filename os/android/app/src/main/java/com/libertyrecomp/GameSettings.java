package com.libertyrecomp;

/**
 * The launcher's choice settings (draw distance, resolution and so on).
 *
 * <p>Every choice is one game setting with a short list of values the game is
 * known to accept, so a saved choice can never hand it something out of range.
 * The first entry, "Default", passes nothing: args.txt and the game's own
 * Display menu decide, as before these settings existed.</p>
 *
 * <p>Plain Java with no Android classes, so it can be tested on a PC.</p>
 */
final class GameSettings {

    /** Launcher preference key of a choice: this plus the setting's name. */
    static final String PREFERENCE_PREFIX = "choice_";

    static final class Choice {
        final String name;
        final String title;
        final String description;
        final String[] labels;
        /** Parallel to labels; "" is "Default". */
        final String[] values;

        private Choice(String name, String title, String description, String... pairs) {
            this.name = name;
            this.title = title;
            this.description = description;
            labels = new String[pairs.length / 2 + 1];
            values = new String[pairs.length / 2 + 1];
            labels[0] = "Default";
            values[0] = "";
            for (int i = 0; i < pairs.length / 2; ++i) {
                values[i + 1] = pairs[2 * i];
                labels[i + 1] = pairs[2 * i + 1];
            }
        }

        /** Position of a saved value; anything unknown counts as "Default". */
        int indexOf(String value) {
            for (int i = 0; i < values.length; ++i) {
                if (values[i].equals(value)) return i;
            }
            return 0;
        }

        /** The game argument for a saved value, or null to pass nothing. */
        String argument(String value) {
            int index = indexOf(value);
            return index == 0 ? null : "--" + name + "=" + values[index];
        }
    }

    // ------------------------------------------------------------------ picture

    static final Choice RESOLUTION = new Choice("gta4_output_height_cap", "Resolution",
            "How sharp the picture is. Lower is blurrier but easier for the phone.",
            "360", "360p (blurry, fastest)", "480", "480p", "540", "540p",
            "720", "720p (sharp, slowest)");
    static final Choice FRAME_LIMIT = new Choice("gta4_frame_limit", "Frame rate limit",
            "The most pictures per second the game may draw. 30 is smooth and keeps the phone "
                    + "cooler. A higher limit only helps if your phone can reach it.",
            "30", "30 FPS", "40", "40 FPS", "60", "60 FPS", "0", "No limit");
    static final Choice ANTI_ALIASING = new Choice("gta4_native_anti_aliasing",
            "Smooth edges (anti-aliasing)",
            "Softens jagged lines on cars and buildings. FXAA is light. SMAA looks a little "
                    + "better and costs more.",
            "off", "Off", "fxaa", "FXAA", "smaa", "SMAA");
    static final Choice TEXTURE_FILTERING = new Choice("gta4_texture_filtering",
            "Texture smoothing",
            "How surfaces look as they get further away. Trilinear is smoother.",
            "bilinear", "Bilinear", "trilinear", "Trilinear");
    static final Choice ANISOTROPY = new Choice("gta4_anisotropic_filtering",
            "Road sharpness (anisotropic)",
            "Keeps roads and walls sharp when you see them at a flat angle. Higher costs a "
                    + "little speed.",
            "1x", "1x (off)", "2x", "2x", "4x", "4x", "8x", "8x");
    static final Choice MOTION_BLUR = new Choice("gta4_motion_blur", "Motion blur",
            "Blurs the picture while you move fast, like a film.",
            "false", "Off", "true", "On");

    // ----------------------------------------------------------- view and world

    static final Choice DRAW_DISTANCE = new Choice("gta4_draw_distance_scale", "Draw distance",
            "How far away buildings and objects appear. Lower is faster. Above 100% needs a "
                    + "strong phone and more memory; if the game closes, go back down.",
            "0.5", "50% (near, fastest)", "0.7", "70%", "1.0", "100% (console)",
            "1.25", "125%", "1.5", "150%", "2.0", "200% (very heavy)");
    static final Choice AUTO_DRAW_DISTANCE = new Choice("gta4_dynamic_draw_distance",
            "Automatic draw distance",
            "Shortens the view for a moment while the game is slow, then brings it back.",
            "true", "On", "false", "Off");
    static final Choice TRAFFIC = densities("gta4_traffic_density_scale", "Cars on the road",
            "How many cars drive around you. Fewer cars is easier for the processor.");
    static final Choice PARKED = densities("gta4_parked_car_density_scale", "Parked cars",
            "How many empty cars stand at the roadside.");
    static final Choice PEDESTRIANS = densities("gta4_ped_density_scale", "People walking",
            "How many people walk on the streets. Fewer people is easier for the processor.");
    static final Choice SCENARIO_PEDESTRIANS = densities("gta4_scenario_ped_density_scale",
            "People standing and sitting",
            "How many people you find doing things: talking, smoking, sitting.");

    // ------------------------------------------------------ shadows, reflections

    static final Choice SHADOW_SIZE = new Choice("gta4_shadow_map_base_size", "Shadow sharpness",
            "Small shadows are blocky but fast. Large shadows are cleaner and use much more "
                    + "graphics power.",
            "128", "Low (blocky, fastest)", "256", "Medium", "512", "High (slow)");
    static final Choice SHADOW_DISTANCE = new Choice("gta4_shadow_distance_scale",
            "Shadow distance",
            "How far from you the sun still casts shadows.",
            "0.5", "Short", "1.0", "Normal", "1.5", "Long", "2.0", "Very long (slow)");
    static final Choice REFLECTION_DISTANCE = new Choice("gta4_reflection_capture_distance",
            "Reflection distance",
            "How much of the city shows up in shiny cars and windows.",
            "near", "Near (fastest)", "original", "Normal", "extended", "Far",
            "far", "Very far (slow)");
    static final Choice REFLECTION_SMOOTHING = new Choice("gta4_reflection_aa",
            "Reflection smoothing",
            "Softens jagged edges inside reflections.",
            "off", "Off", "original", "Normal");
    static final Choice REFLECTION_SAVER = new Choice("gta4_fps_guard",
            "Automatic reflection saver",
            "While the game is slow, car reflections update half as often.",
            "2", "On", "0", "Off");

    static final Choice[] ALL = {
            RESOLUTION, FRAME_LIMIT, ANTI_ALIASING, TEXTURE_FILTERING, ANISOTROPY, MOTION_BLUR,
            DRAW_DISTANCE, AUTO_DRAW_DISTANCE, TRAFFIC, PARKED, PEDESTRIANS, SCENARIO_PEDESTRIANS,
            SHADOW_SIZE, SHADOW_DISTANCE, REFLECTION_DISTANCE, REFLECTION_SMOOTHING,
            REFLECTION_SAVER,
    };

    private static Choice densities(String name, String title, String description) {
        return new Choice(name, title, description,
                "0.2", "Very few", "0.3", "Few", "0.5", "Some", "0.7", "Many",
                "1.0", "Full (console)", "1.25", "Crowded (slow)");
    }

    /** Whether an argument is one of the values offered above. */
    static boolean isOffered(String argument) {
        for (Choice choice : ALL) {
            for (int i = 1; i < choice.values.length; ++i) {
                if (argument.equals("--" + choice.name + "=" + choice.values[i])) return true;
            }
        }
        return false;
    }

    private GameSettings() {}
}

{
  lib,
  writeText,
  dpdfnet-ladspa,
  cfg,
}:

# The PipeWire config of studiomic, as a pure function of the options. The
# service runs it as `pipewire -c <file>` (a filter-chain in its own client
# process); tools/pw-run runs the same file against a live PipeWire to test it,
# and tools/chain_host.py runs it offline. PipeWire reads JSON as config.
#
# By default the whole chain runs inside one fused LADSPA node (`studiomic_voice`
# in dpdfnet_ladspa.so), sharing a single causal STFT (n_fft=960, hop=480, 60 ms
# total latency) with zero extra FFTs, zero PipeWire inter-node copies, and no
# LSP Plugins overhead:
#
#   1. DPDFNet (native W7A8 AVX2/AVX-VNNI) + output-guided adaptive silence bypass
#   2. STFT speech-relative soft downward expander (cleans room decay & gaps)
#   3. STFT sibilant-ratio dynamic de-esser (4.5-10.5 kHz, leaves vowels intact)
#   4. STFT 80 Hz high-pass + fitted 481-bin linear-phase studio EQ curve
#   5. Speech-gated causal AGC -> targetLufs, capped at maxGainDb
#   6. Gentle 1.5:1 soft-knee RMS studio compressor (-18 dB, preserves natural DR)
#   7. Soft peak limiter (-2.2 dBFS knee) + +-0.89 (-1.01 dBFS) ceiling
#
# If the user supplies custom `eqBands`, the built-in studio EQ curve is turned
# off and the custom PipeWire biquad nodes are appended with a final clamp.

let
  useCustomEq = cfg.eq && cfg.eqBands != [ ];
  bq = name: label: freq: q: gain: {
    type = "builtin";
    inherit name label;
    control = {
      Freq = freq;
      Q = q;
    }
    // lib.optionalAttrs (gain != null) { Gain = gain; };
  };

  nodes = [
    {
      type = "ladspa";
      name = "studiomic";
      plugin = "${dpdfnet-ladspa}/lib/ladspa/dpdfnet_ladspa.so";
      label = "studiomic_voice";
      control = {
        "Attenuation limit (dB)" = cfg.attenuationLimitDb;
        "Target loudness (LUFS)" = cfg.targetLufs;
        "Max gain (dB)" = cfg.maxGainDb;
        "Studio EQ" = if (cfg.eq && !useCustomEq) then 1 else 0;
        "Dynamics" = if cfg.dynamics then 1 else 0;
        "Silence bypass" = if cfg.silenceBypass then 1 else 0;
      };
    }
  ]
  ++ lib.optionals useCustomEq (
    (lib.imap1 (i: b: bq "eq${toString i}" "bq_${b.type}" b.freq b.q b.gain) cfg.eqBands)
    ++ [
      {
        type = "builtin";
        name = "ceiling";
        label = "clamp";
        control = {
          Min = -0.89;
          Max = 0.89;
        };
      }
    ]
  );

  portIn = n: if n.type == "builtin" then "In" else "Input";
  portOut = n: if n.type == "builtin" then "Out" else "Output";
  links = lib.zipListsWith (a: b: {
    output = "${a.name}:${portOut a}";
    input = "${b.name}:${portIn b}";
  }) (lib.init nodes) (lib.tail nodes);
  first = lib.head nodes;
  last = lib.last nodes;

  conf = {
    "context.properties"."log.level" = 2;
    "context.spa-libs" = {
      "audio.convert.*" = "audioconvert/libspa-audioconvert";
      "support.*" = "support/libspa-support";
    };
    "context.modules" = [
      {
        name = "libpipewire-module-rt";
        args."nice.level" = -11;
        flags = [
          "ifexists"
          "nofail"
        ];
      }
      { name = "libpipewire-module-protocol-native"; }
      { name = "libpipewire-module-client-node"; }
      { name = "libpipewire-module-adapter"; }
      {
        name = "libpipewire-module-filter-chain";
        args = {
          "node.description" = cfg.description;
          "media.name" = cfg.description;
          "filter.graph" = {
            inherit nodes links;
            inputs = [ "${first.name}:${portIn first}" ];
            outputs = [ "${last.name}:${portOut last}" ];
          };
          "audio.rate" = 48000;
          "audio.position" = [ "MONO" ];
          "capture.props" = {
            "node.name" = "${cfg.nodeName}.capture";
            "node.passive" = true;
            # With the selector on, it links the best microphone to this input
            # itself, and WirePlumber must not also link the default source.
            "node.autoconnect" = !cfg.autoSelect.enable;
            # Ask for 1024 samples (21.3 ms) per cycle so even wake-up hops sit
            # far below the real-time budget.
            "node.latency" = "1024/48000";
          };
          "playback.props" = {
            "node.name" = cfg.nodeName;
            "media.class" = "Audio/Source";
            "priority.session" = cfg.priority;
          };
        };
      }
    ];
  };
in
writeText "studiomic.conf" (builtins.toJSON conf)

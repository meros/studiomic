## services\.studiomic\.enable



Whether to enable studiomic, a clean, leveled virtual microphone with measured microphone choice\.



*Type:*
boolean



*Default:*

```nix
false
```



*Example:*

```nix
true
```



## services\.studiomic\.package



The DPDFNet LADSPA plugin\. Its ` defaultModel ` is overridden by ` model `\.



*Type:*
package



*Default:*

```nix
studiomic.packages.${system}.dpdfnet-ladspa
```



## services\.studiomic\.attenuationLimitDb

The most the model may remove, in dB\. 100 is the model’s full effect\.
A lower value mixes the original back in, which sounds more natural and
leaves more noise\.



*Type:*
integer or floating point number between 0 and 100 (both inclusive)



*Default:*

```nix
100
```



## services\.studiomic\.autoSelect\.enable



Choose the microphone by measurement\. ` studiomic-select ` opens every
microphone at once, scores what each recorded while somebody spoke,
and links the best one to the filter’s input\. It switches live, only
when another microphone is clearly better, only between phrases, and
not more often than ` dwellSeconds `\. A microphone that delivers digital
silence (muted, unplugged) or that heard none of the speech another one
heard is never chosen\. Every candidate microphone is open while it runs,
so a desktop may show the microphone as in use\. Off: WirePlumber links
the default source\.



*Type:*
boolean



*Default:*

```nix
true
```



## services\.studiomic\.autoSelect\.dwellSeconds



Least time between two switches\.



*Type:*
positive integer, meaning >0



*Default:*

```nix
60
```



## services\.studiomic\.autoSelect\.intervalSeconds



Time between two measurements\.



*Type:*
positive integer, meaning >0



*Default:*

```nix
5
```



## services\.studiomic\.autoSelect\.onDemand



Open no microphone until an application reads the voice filter’s output
(a call, a recorder), and close every microphone again 15 s after the
last reader leaves\. Opening the microphone of a Bluetooth headset makes
WirePlumber switch the headset from music (A2DP) to call (HFP) quality,
so without this the headset drops to call quality for as long as the
selector runs, call or no call\. The first seconds of a call take the
choice from the last call, or the ladder\. Off: every candidate is open
all the time\.



*Type:*
boolean



*Default:*

```nix
true
```



## services\.studiomic\.autoSelect\.pattern



Regular expression of the PipeWire node names that may be chosen\.



*Type:*
string



*Default:*

```nix
"^(alsa_input|bluez_input)[.]"
```



## services\.studiomic\.description



Name that apps show for the virtual microphone\.



*Type:*
string



*Default:*

```nix
"Studiomic"
```



## services\.studiomic\.dynamics



Fused studio dynamics inside ` studiomic_voice `: speech-relative soft
downward expander (cleans room decay and inter-word gaps), sibilant-ratio
dynamic de-esser, speech-gated auto gain, gentle 1\.5:1 soft-knee
compressor, and soft peak limiter under -1 dBFS\.



*Type:*
boolean



*Default:*

```nix
true
```



## services\.studiomic\.eq



Voice EQ after the high-pass (the bands in ` eqBands `)\.



*Type:*
boolean



*Default:*

```nix
true
```



## services\.studiomic\.eqBands



Optional custom biquad EQ bands applied when ` eq ` is on\. When left empty
(the default), ` studiomic_voice ` uses its built-in 481-bin linear-phase
studio EQ curve fitted third-octave band by band to the offline reference
(docs/design\.md)\. Setting a non-empty list replaces the built-in curve with
these PipeWire biquad filters\.



*Type:*
list of (submodule)



*Default:*

```nix
[ ]
```



## services\.studiomic\.eqBands\.\*\.freq



Centre or corner frequency in Hz\.



*Type:*
integer or floating point number between 20 and 20000 (both inclusive)



## services\.studiomic\.eqBands\.\*\.gain



Gain in dB\.



*Type:*
integer or floating point number between -24 and 24 (both inclusive)



## services\.studiomic\.eqBands\.\*\.q



Quality factor\.



*Type:*
positive integer or floating point number, meaning >0



## services\.studiomic\.eqBands\.\*\.type



Filter shape (RBJ audio-EQ cookbook biquad)\.



*Type:*
one of “lowshelf”, “peaking”, “highshelf”



## services\.studiomic\.makeDefault



Make the virtual microphone the default microphone when the service
starts\. WirePlumber remembers a microphone picked by hand and that choice
beats any priority, so the service sets the remembered default itself\.
Off: pick it in a sound panel, or run ` wpctl set-default <id> `\.



*Type:*
boolean



*Default:*

```nix
true
```



## services\.studiomic\.maxGainDb



The most the auto gain may raise a quiet microphone, in dB\.



*Type:*
integer or floating point number between 0 and 60 (both inclusive)



*Default:*

```nix
24
```



## services\.studiomic\.model



DPDFNet model\. Both ` dpdfnet2_48khz_hr ` (light, default) and ` dpdfnet8_48khz_hr `
(quality) run on Ceva’s native W7A8 AVX2/AVX-VNNI C runtime when AVX2 and FMA
are present and the weights SHA-256 matches, falling back to ONNX Runtime
otherwise\. On the project’s 60 s recording, ` dpdfnet2_48khz_hr ` runs 2\.2 to
2\.4 times faster per active frame than ` dpdfnet8_48khz_hr ` while matching or
beating it on DNSMOS once paired with the fused studio post-processor\.



*Type:*
one of “dpdfnet2_48khz_hr”, “dpdfnet8_48khz_hr”



*Default:*

```nix
"dpdfnet2_48khz_hr"
```



## services\.studiomic\.nodeName



PipeWire node name of the virtual microphone\.



*Type:*
string



*Default:*

```nix
"studiomic"
```



## services\.studiomic\.priority



` priority.session ` of the virtual microphone\. Above every physical
microphone (the ladder ends at 2000), so it is preferred as the default\.
0 keeps the default on the hardware\.



*Type:*
signed integer



*Default:*

```nix
3000
```



## services\.studiomic\.selectorPackage



The microphone selector (` studiomic-select `)\.



*Type:*
package



*Default:*

```nix
studiomic.packages.${system}.studiomic-select
```



## services\.studiomic\.silenceBypass



Skip neural inference during quiet room tone after a 350 ms hangover,
waking with a 30 ms pre-roll on speech or keystroke transients\. Cuts call
CPU use drastically while keeping pauses silent and onsets intact\.



*Type:*
boolean



*Default:*

```nix
true
```



## services\.studiomic\.sourcePriorities



The ladder of physical microphones by kind of device, highest priority
first\. It decides before anything is measured, and when nothing can be
measured, because the distance from the mouth sets the signal-to-noise
ratio more than any other factor: a headset or desk microphone beats a
webcam, and a webcam beats a laptop array\. Later rules win when two match\.



*Type:*
list of (submodule)



*Default:*

```nix
[
  {
    match = "~alsa_input\\..*sof_sdw\\.pro-input-.*";
    priority = 500;
  }
  {
    match = "~bluez_input\\..*";
    monitor = "bluez";
    priority = 1500;
  }
  {
    match = "~alsa_input\\.usb-.*";
    priority = 1900;
  }
  {
    match = "~alsa_input\\.usb-.*(OBSBOT|Camera|Webcam|C920|C922|Brio).*";
    priority = 800;
  }
]
```



## services\.studiomic\.sourcePriorities\.\*\.key



The node property to match\.



*Type:*
string



*Default:*

```nix
"node.name"
```



## services\.studiomic\.sourcePriorities\.\*\.match



PipeWire match value; a leading ` ~ ` makes it a regular expression\.



*Type:*
string



## services\.studiomic\.sourcePriorities\.\*\.monitor



Which WirePlumber device monitor the node comes from\.



*Type:*
one of “alsa”, “bluez”



*Default:*

```nix
"alsa"
```



## services\.studiomic\.sourcePriorities\.\*\.priority



` priority.session ` for the matching nodes\.



*Type:*
signed integer



## services\.studiomic\.targetLufs



Loudness of speech after the auto gain, in LUFS\.



*Type:*
integer or floating point number between -60 and 0 (both inclusive)



*Default:*

```nix
-23
```



use std::collections::VecDeque;
use std::sync::{
    Arc, Mutex,
    atomic::{AtomicBool, AtomicU64, Ordering},
};

use audiopus::{Channels, SampleRate, coder::Decoder};
use cpal::traits::{DeviceTrait, HostTrait, StreamTrait};
use nnnoiseless::DenoiseState;

/// Phone -> PC microphone uplink packet prefix.
///
/// Layout (little-endian):
/// ```text
///   0..8   "AS2P_MIC"
///   8..12  seq (u32)
///  12..    Opus 48 kHz mono payload (20 ms / 960 samples)
/// ```
pub const MIC_PREFIX: &[u8] = b"AS2P_MIC";
pub const MIC_HEADER_LEN: usize = 12;
pub const MIC_SAMPLE_RATE: u32 = 48_000;
pub const MIC_FRAME_SAMPLES: usize = 960; // 20 ms at 48 kHz mono

/// Hard cap on queued voice PCM (~120 ms) so Wi-Fi hiccups never create
/// multi-second lag in voice calls.
const MAX_QUEUED_SAMPLES: usize = (MIC_SAMPLE_RATE as usize * 120) / 1000;
/// Trim back to ~40 ms when the cap is exceeded.
const TARGET_QUEUED_SAMPLES: usize = (MIC_SAMPLE_RATE as usize * 40) / 1000;

/// Parses an `AS2P_MIC` uplink packet into `(seq, opus_payload)`.
pub fn parse_mic_packet(buf: &[u8]) -> Option<(u32, &[u8])> {
    if buf.len() <= MIC_HEADER_LEN || &buf[0..8] != MIC_PREFIX {
        return None;
    }
    let seq = u32::from_le_bytes(buf[8..12].try_into().ok()?);
    Some((seq, &buf[12..]))
}

/// Returns true if a Windows playback (render) device name belongs to a
/// supported virtual audio cable (VB-CABLE Input or OSS Virtual-Audio-Driver).
pub fn is_virtual_cable_render_name(name: &str) -> bool {
    let lower = name.to_ascii_lowercase();
    if lower.contains("cable output") {
        return false;
    }
    lower.contains("cable input")
        || lower.contains("vb-audio virtual")
        || lower.contains("virtual audio driver")
        || (lower.contains("virtual") && lower.contains("cable"))
}

/// Detects an installed virtual audio cable playback endpoint via `cpal`.
pub fn detect_virtual_cable_render_name() -> Option<String> {
    let host = cpal::default_host();
    let devices = host.output_devices().ok()?;
    for dev in devices {
        if let Ok(name) = dev.name() {
            if is_virtual_cable_render_name(&name) {
                return Some(name);
            }
        }
    }
    None
}

/// Applies `nnnoiseless` (RNNoise) to a 48 kHz mono `[-1.0, 1.0]` PCM buffer in place.
///
/// `nnnoiseless` operates on 480-sample (10 ms) chunks scaled to `i16` range
/// `[-32768.0, 32767.0]`. Feeding unscaled `[-1.0, 1.0]` floats causes RNNoise to
/// classify speech as silence and mute the signal.
pub fn denoise_pcm_in_place(denoiser: &mut DenoiseState<'_>, pcm: &mut [f32]) {
    let mut in_chunk = [0.0f32; DenoiseState::FRAME_SIZE];
    let mut out_chunk = [0.0f32; DenoiseState::FRAME_SIZE];

    for chunk in pcm.chunks_exact_mut(DenoiseState::FRAME_SIZE) {
        for (dst, &src) in in_chunk.iter_mut().zip(chunk.iter()) {
            *dst = (src * 32768.0).clamp(-32768.0, 32767.0);
        }
        denoiser.process_frame(&mut out_chunk, &in_chunk);
        for (dst, &src) in chunk.iter_mut().zip(out_chunk.iter()) {
            *dst = (src / 32768.0).clamp(-1.0, 1.0);
        }
    }
}

pub struct MicReceiver {
    _stream: cpal::Stream,
    decoder: Decoder,
    denoiser: Box<DenoiseState<'static>>,
    denoise_enabled: Arc<AtomicBool>,
    queue: Arc<Mutex<VecDeque<f32>>>,
    packets_received: Arc<AtomicU64>,
    device_name: String,
    decode_scratch: Vec<f32>,
}

impl MicReceiver {
    /// Opens a playback stream targeting the first detected virtual audio cable
    /// (VB-CABLE Input or OSS Virtual-Audio-Driver).
    pub fn open(denoise_enabled: Arc<AtomicBool>) -> Result<Self, String> {
        let host = cpal::default_host();
        let devices = host
            .output_devices()
            .map_err(|e| format!("Failed to enumerate audio outputs: {}", e))?;

        let mut selected = None;
        for dev in devices {
            if let Ok(name) = dev.name() {
                if is_virtual_cable_render_name(&name) {
                    selected = Some((dev, name));
                    break;
                }
            }
        }

        let (device, device_name) = selected.ok_or_else(|| {
            "No virtual audio cable found. Install VB-CABLE or Virtual-Audio-Driver.".to_string()
        })?;

        let default_cfg = device
            .default_output_config()
            .map_err(|e| format!("Virtual cable config error: {}", e))?;

        let channels = default_cfg.channels() as usize;
        let sample_rate = default_cfg.sample_rate();
        let stream_config: cpal::StreamConfig = default_cfg.into();

        let queue: Arc<Mutex<VecDeque<f32>>> =
            Arc::new(Mutex::new(VecDeque::with_capacity(MAX_QUEUED_SAMPLES)));
        let queue_cb = queue.clone();

        let ratio = MIC_SAMPLE_RATE as f64 / sample_rate as f64;
        let mut frac_pos: f64 = 0.0;
        let mut last_sample: f32 = 0.0;

        let stream = device
            .build_output_stream(
                &stream_config,
                move |data: &mut [f32], _: &cpal::OutputCallbackInfo| {
                    let mut q = match queue_cb.lock() {
                        Ok(g) => g,
                        Err(_) => {
                            data.fill(0.0);
                            return;
                        }
                    };

                    if sample_rate == MIC_SAMPLE_RATE {
                        for frame in data.chunks_mut(channels) {
                            let s = q.pop_front().unwrap_or(0.0);
                            for ch in frame.iter_mut() {
                                *ch = s;
                            }
                        }
                    } else {
                        // Simple linear fallback if the virtual cable isn't set to 48 kHz.
                        for frame in data.chunks_mut(channels) {
                            while frac_pos >= 1.0 {
                                last_sample = q.pop_front().unwrap_or(0.0);
                                frac_pos -= 1.0;
                            }
                            let next_sample = q.front().copied().unwrap_or(last_sample);
                            let s = last_sample + (next_sample - last_sample) * (frac_pos as f32);
                            frac_pos += ratio;
                            for ch in frame.iter_mut() {
                                *ch = s;
                            }
                        }
                    }
                },
                |err| eprintln!("Virtual cable output stream error: {}", err),
                None,
            )
            .map_err(|e| format!("Failed to open virtual cable stream: {}", e))?;

        stream
            .play()
            .map_err(|e| format!("Failed to start virtual cable stream: {}", e))?;

        let decoder = Decoder::new(SampleRate::Hz48000, Channels::Mono)
            .map_err(|e| format!("Failed to create Opus mic decoder: {:?}", e))?;

        Ok(Self {
            _stream: stream,
            decoder,
            denoiser: DenoiseState::new(),
            denoise_enabled,
            queue,
            packets_received: Arc::new(AtomicU64::new(0)),
            device_name,
            decode_scratch: vec![0.0f32; MIC_FRAME_SAMPLES * 2],
        })
    }

    pub fn device_name(&self) -> &str {
        &self.device_name
    }

    pub fn packets_received(&self) -> u64 {
        self.packets_received.load(Ordering::Relaxed)
    }

    /// Decodes an incoming 48 kHz mono Opus frame, optionally denoises it with
    /// `nnnoiseless`, and enqueues it for the virtual cable output stream.
    pub fn push_opus_packet(&mut self, payload: &[u8]) {
        let decoded = match self
            .decoder
            .decode_float(Some(payload), &mut self.decode_scratch, false)
        {
            Ok(n) if n > 0 => n,
            _ => return,
        };

        let pcm = &mut self.decode_scratch[..decoded];
        if self.denoise_enabled.load(Ordering::Relaxed) {
            denoise_pcm_in_place(&mut self.denoiser, pcm);
        }

        if let Ok(mut q) = self.queue.lock() {
            q.extend(pcm.iter().copied());
            if q.len() > MAX_QUEUED_SAMPLES {
                let drop_count = q.len() - TARGET_QUEUED_SAMPLES;
                q.drain(0..drop_count);
            }
        }
        self.packets_received.fetch_add(1, Ordering::Relaxed);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn mic_packet_parses_valid_and_rejects_short_or_foreign() {
        let mut pkt = Vec::new();
        pkt.extend_from_slice(MIC_PREFIX);
        pkt.extend_from_slice(&42u32.to_le_bytes());
        pkt.extend_from_slice(&[0x11, 0x22, 0x33]);

        let parsed = parse_mic_packet(&pkt);
        assert_eq!(parsed, Some((42, &[0x11u8, 0x22, 0x33][..])));

        assert_eq!(parse_mic_packet(b"AS2P_MIC1234"), None); // empty payload
        assert_eq!(parse_mic_packet(b"AS2P_AUDIO123456"), None);
    }

    #[test]
    fn recognizes_virtual_cable_render_names() {
        assert!(is_virtual_cable_render_name("CABLE Input (VB-Audio Virtual Cable)"));
        assert!(is_virtual_cable_render_name("Speakers (Virtual Audio Driver)"));
        assert!(!is_virtual_cable_render_name("CABLE Output (VB-Audio Virtual Cable)"));
        assert!(!is_virtual_cable_render_name("Speakers (Realtek High Definition Audio)"));
    }

    #[test]
    fn denoise_pcm_in_place_preserves_bounds_on_20ms_frame() {
        let mut denoiser = DenoiseState::new();
        let mut pcm = vec![0.0f32; MIC_FRAME_SAMPLES];
        for (i, s) in pcm.iter_mut().enumerate() {
            *s = (i as f32 * 0.05).sin() * 0.5;
        }
        denoise_pcm_in_place(&mut denoiser, &mut pcm);
        assert!(pcm.iter().all(|s| s.is_finite() && *s >= -1.0 && *s <= 1.0));
    }
}

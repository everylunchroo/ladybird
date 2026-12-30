/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

//! RTCStatsReport, https://w3c.github.io/webrtc-pc/#rtcstatsreport-object

use ak::Utf16String;
use libjs_rust::api::{Gc, JSONObject, Map, MarkedVec, Must, PropertyKey, PropertyKind, Trace, Utf16View, Value, Vm};

use crate::bindings::conversions::ToJs;
use crate::bindings::interface::{Wrappable, allocate};
use crate::bindings::maplike::Maplike;
use crate::bindings::world::BrandedCallContext;
use crate::bindings::world::{StoredPromise, StoredValue};

// https://w3c.github.io/webrtc-stats/#dom-rtcstats
#[cfg_attr(
    web_idl_bindings,
    expect(
        dead_code,
        reason = "the report holds the statistics as the objects that the WebRTC helper describes"
    )
)]
pub(crate) struct RTCStats {
    pub(crate) timestamp: f64,
    pub(crate) r#type: Utf16String,
    pub(crate) id: Utf16String,
}

// https://w3c.github.io/webrtc-pc/#rtcstatsreport-object
// NB: The report is a read-only maplike<DOMString, object>, whose values are plain objects of the statistics that the
//     WebRTC helper reported.
#[derive(Trace)]
pub(crate) struct RTCStatsReport {
    entries: Vec<(Utf16String, StoredValue)>,
}

impl Wrappable for RTCStatsReport {}

impl Maplike for RTCStatsReport {
    fn map_size(&self) -> usize {
        self.entries.len()
    }

    fn map_entries(&self, cx: &BrandedCallContext<'_>) -> Gc<Map> {
        let map_entries = Map::create(cx.vm(), cx.realm());
        for (key, value) in &self.entries {
            let key = key.clone().to_js(cx).expect("a string converts to a JS value");
            // NB: The objects of the statistics are of the realm of the report, which script of another world sees as
            //     clones in its own realm.
            map_entries.map_set(cx.vm(), key, value.load(cx).raw());
        }
        map_entries
    }

    fn map_value(&self, _: &BrandedCallContext<'_>, key: &Utf16String) -> Option<Value> {
        let entry = self.entries.iter().find(|entry| &entry.0 == key)?;
        Some(entry.1.raw())
    }
}

/// Resolves the promise with the wrapper, in the realm of the promise, of a new RTCStatsReport of the statistics that
/// the WebRTC helper reported, as the UTF-8 JSON text of an object whose properties are the statistics. Returns false,
/// and leaves the promise alone, where the text is not such an object.
pub(super) fn resolve_promise_with_stats_report(
    vm: &Vm,
    promise: StoredPromise,
    reports: &[u8],
    decoded_video_frame_counts: impl Fn(u32) -> (u32, u32),
) -> bool {
    let Ok(reports) = core::str::from_utf8(reports) else {
        return false;
    };
    let reports = Utf16String::from_utf8(reports);
    let Ok(parsed) = JSONObject::parse_json(vm, Utf16View::of_string(&reports), None) else {
        return false;
    };
    if !parsed.is_object() {
        return false;
    }
    let object = parsed.as_object();
    let keys = object.enumerable_own_property_names(vm, PropertyKind::Key).must();
    let entries = MarkedVec::with_capacity(vm, keys.values().len());
    let key_type = PropertyKey::from_utf8("type");
    let key_kind = PropertyKey::from_utf8("kind");
    let key_ssrc = PropertyKey::from_utf8("ssrc");
    let key_frames_decoded = PropertyKey::from_utf8("framesDecoded");
    let key_key_frames_decoded = PropertyKey::from_utf8("keyFramesDecoded");
    for key in keys.values().iter().copied() {
        let name = key.to_utf16_string(vm).must();
        let entry = object.get(vm, &PropertyKey::from_value(vm, key).must()).must();
        if entry.is_object() {
            // https://w3c.github.io/webrtc-stats/#dom-rtcinboundrtpstreamstats-framesdecoded
            // The backend doesn't decode video, so we count frames delivered to the receiver's track as decoded.
            let entry_object = entry.as_object();
            let entry_type = entry_object.get(vm, &key_type).must();
            let entry_kind = entry_object.get(vm, &key_kind).must();
            let entry_ssrc = entry_object.get(vm, &key_ssrc).must();
            if entry_type.is_string()
                && entry_kind.is_string()
                && entry_ssrc.is_finite_number()
                && entry_type.to_utf16_string(vm).must().to_utf8_lossy() == "inbound-rtp"
                && entry_kind.to_utf16_string(vm).must().to_utf8_lossy() == "video"
            {
                let ssrc_f64 = entry_ssrc.as_f64();
                if ssrc_f64 >= 0.0 && ssrc_f64 <= f64::from(u32::MAX) && ssrc_f64.trunc() == ssrc_f64 {
                    #[expect(
                        clippy::cast_possible_truncation,
                        clippy::cast_sign_loss,
                        reason = "checked to be an exact integer within 0..=u32::MAX"
                    )]
                    let (frames, key_frames) = decoded_video_frame_counts(ssrc_f64 as u32);
                    entry_object
                        .create_data_property_or_throw(vm, &key_frames_decoded, Value::from_f64(f64::from(frames)))
                        .must();
                    entry_object
                        .create_data_property_or_throw(
                            vm,
                            &key_key_frames_decoded,
                            Value::from_f64(f64::from(key_frames)),
                        )
                        .must();
                }
            }
            entries.push((name, entry));
        }
    }
    let report = allocate(vm, |_| RTCStatsReport {
        entries: entries
            .to_vec()
            .into_iter()
            .map(|(name, entry)| (name, StoredValue::from(entry)))
            .collect(),
    });
    promise.resolve(vm, report);
    true
}

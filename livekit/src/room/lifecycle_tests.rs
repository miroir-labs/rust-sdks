// Copyright 2026 LiveKit, Inc.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

use super::*;
use libwebrtc::{
    audio_source::{native::NativeAudioSource, AudioSourceOptions},
    prelude::{RtcAudioSource, RtcVideoSource, VideoResolution},
    video_source::native::NativeVideoSource,
};
use livekit_token::{AccessToken, VideoGrants};
use std::sync::Once;

/// Connects a single room so synthetic peers have no background server updates.
async fn test_room() -> (Room, mpsc::UnboundedReceiver<RoomEvent>) {
    let room_name = format!("lifecycle_{}", libwebrtc::native::create_random_uuid());
    connect_room(&room_name, "local").await
}

async fn connect_room(room: &str, identity: &str) -> (Room, mpsc::UnboundedReceiver<RoomEvent>) {
    let key = std::env::var("LIVEKIT_API_KEY").unwrap_or_else(|_| "devkey".into());
    let secret = std::env::var("LIVEKIT_API_SECRET").unwrap_or_else(|_| "secret".into());
    let url = std::env::var("LIVEKIT_URL").unwrap_or_else(|_| "http://localhost:7880".into());
    let token = AccessToken::with_api_key(&key, &secret)
        .with_grants(VideoGrants { room_join: true, room: room.to_string(), ..Default::default() })
        .with_identity(identity)
        .to_jwt()
        .unwrap();
    Room::connect(&url, &token, RoomOptions::default()).await.unwrap()
}

/// Describes an encrypted peer unknown to the server, eliminating background-event retention.
fn remote_info() -> proto::ParticipantInfo {
    proto::ParticipantInfo {
        sid: "PA_remote".into(),
        identity: "remote".into(),
        state: proto::participant_info::State::Active as i32,
        tracks: vec![proto::TrackInfo {
            sid: "TR_video".into(),
            r#type: proto::TrackType::Video as i32,
            encryption: proto::encryption::Type::Gcm as i32,
            ..Default::default()
        }],
        ..Default::default()
    }
}

/// Waits for task teardown and verifies destruction of every observed owner.
async fn assert_released(probes: &[&dyn Fn() -> bool]) {
    tokio::time::timeout(Duration::from_secs(10), async {
        while probes.iter().any(|probe| !probe()) {
            tokio::time::sleep(Duration::from_millis(10)).await;
        }
    })
    .await
    .expect("room, participant, or publication retained after teardown");
}

/// With no background peer events, keeping a receiver undrained must not retain remote state.
#[tokio::test]
async fn close_with_undrained_receiver_releases_encrypted_remote() {
    let (room, mut events) = test_room().await;
    room.inner.handle_participant_update(vec![remote_info()]);
    let participant = room.remote_participants().into_values().next().unwrap();
    let publication = participant.track_publications().into_values().next().unwrap();
    // This synthetic track has no RTP receiver for E2EE setup. Real encrypted subscriptions
    // are covered by room_test; retain the production unsubscribe and encryption callbacks.
    participant.on_track_subscribed(|_, _, _| {});
    let source = NativeVideoSource::new(VideoResolution { width: 64, height: 64 }, false);
    let local = LocalVideoTrack::create_video_track("video", RtcVideoSource::Native(source));
    let track = RemoteVideoTrack::new(publication.sid(), "video".into(), local.rtc_track());
    publication.set_track(Some(RemoteTrack::Video(track)));
    assert!(participant.is_encrypted());

    let participant_dropped = participant.drop_probe();
    let publication_dropped = publication.drop_probe();
    let session_dropped = room.drop_probe();
    drop(participant);
    drop(publication);
    drop(local);
    while events.try_recv().is_ok() {}

    room.close().await.unwrap();
    drop(room);
    // Deliberately do not drain or drop the receiver until destruction is established.
    assert_released(&[&session_dropped, &participant_dropped, &publication_dropped]).await;
    while let Ok(event) = events.try_recv() {
        assert!(
            !matches!(
                event,
                RoomEvent::TrackUnsubscribed { .. }
                    | RoomEvent::TrackUnpublished { .. }
                    | RoomEvent::ParticipantDisconnected(_)
                    | RoomEvent::ParticipantEncryptionStatusChanged { .. }
            ),
            "unexpected teardown notification: {event:?}"
        );
    }
}

/// An update holding a participant outside the drained map must not recreate ownership cycles.
///
/// Only a completed close is checked here: idling after a cancelled close can crash in
/// `engine_task`, which drops queued transceivers after their peer connection is torn down
/// (<https://github.com/livekit/rust-sdks/issues/1655>). Cancellation is covered by the
/// `test_cancelled_close_*` tests in `room_test`.
#[tokio::test]
async fn update_after_remote_map_drain_releases_participant() {
    let (room, mut events) = test_room().await;
    let mut info = remote_info();
    room.inner.handle_participant_update(vec![info.clone()]);
    // Model an update paused immediately after lookup, before it mutates publications.
    let participant =
        room.inner.get_participant_by_identity(&info.identity.clone().into()).unwrap();
    let participant_dropped = participant.drop_probe();
    let original_publication = participant.track_publications().into_values().next().unwrap();
    let original_dropped = original_publication.drop_probe();
    drop(original_publication);

    // Resume the update after a teardown snapshot has relinquished the map's ownership.
    room.inner.release_remote_participants();
    assert!(participant.track_publications().is_empty());
    info.tracks[0].sid = "TR_late".into();
    participant.update_info(info);
    assert!(participant.track_publications().is_empty(), "late update restored publications");
    // New participants must also be rejected once the teardown snapshot has been taken.
    room.inner.handle_participant_update(vec![remote_info()]);
    assert!(room.remote_participants().is_empty());
    let session_dropped = room.drop_probe();
    room.close().await.unwrap();
    drop(room);
    drop(participant);
    // Update notifications legitimately retain the participant until consumed.
    while events.try_recv().is_ok() {}
    assert_released(&[&session_dropped, &participant_dropped, &original_dropped]).await;
}

/// Explicit unpublish and reconnect compete for the same publication. Verify that only
/// one can claim it in either order and that the unpublish event identifies the winner.
#[tokio::test]
async fn reconnect_claim_respects_explicit_unpublish() {
    let (room, mut events) = test_room().await;
    let participant = room.local_participant();
    for for_republish in [false, true] {
        let source = NativeVideoSource::new(VideoResolution { width: 64, height: 64 }, false);
        let track = LocalVideoTrack::create_video_track(
            &format!("republish-{for_republish}"),
            RtcVideoSource::Native(source),
        );

        let publication = participant
            .publish_track(LocalTrack::Video(track), TrackPublishOptions::default())
            .await
            .unwrap();
        let sid = publication.sid();

        if for_republish {
            assert!(participant.take_track_for_republish(&sid).is_some());
            assert!(participant.unpublish_track(&sid).await.is_err());
        } else {
            participant.unpublish_track(&sid).await.unwrap();
            // Reconnect already saved the SID, but the explicit unpublish claimed it first.
            assert!(participant.take_track_for_republish(&sid).is_none());
        }

        // Skip unrelated events and take the publication from the first LocalTrackUnpublished.
        let unpublished = loop {
            if let RoomEvent::LocalTrackUnpublished { publication, .. } = events.try_recv().unwrap()
            {
                break publication;
            }
        };
        assert_eq!(unpublished.sid(), sid);
        assert_eq!(unpublished.was_unpublished_for_republish(), for_republish);
    }
    room.close().await.unwrap();
}

struct RoomErrorRecorder;

static ROOM_ERRORS: Mutex<Vec<String>> = Mutex::new(Vec::new());
static LOGGER_INIT: Once = Once::new();

impl log::Log for RoomErrorRecorder {
    fn enabled(&self, metadata: &log::Metadata) -> bool {
        metadata.level() <= log::Level::Error && metadata.target() == "livekit::room"
    }

    fn log(&self, record: &log::Record) {
        if self.enabled(record.metadata()) {
            ROOM_ERRORS.lock().push(record.args().to_string());
        }
    }

    fn flush(&self) {}
}

fn install_room_error_recorder() {
    LOGGER_INIT.call_once(|| {
        static RECORDER: RoomErrorRecorder = RoomErrorRecorder;
        let _ = log::set_logger(&RECORDER);
        log::set_max_level(log::LevelFilter::Error);
    });
    ROOM_ERRORS.lock().clear();
}

/// An in-flight `MediaTrack` arriving after `release_remote_participants()` during `Room::close()`
/// must not log `received track from an unknown participant` at `ERROR`, while an open room must
/// still report genuinely unknown participants.
#[tokio::test]
async fn media_track_after_remote_map_drain_does_not_log_error() {
    install_room_error_recorder();

    let room_name = format!("lifecycle_{}", libwebrtc::native::create_random_uuid());
    let (pub_room, _pub_events) = connect_room(&room_name, "pub").await;
    let (sub_room, mut sub_events) = connect_room(&room_name, "sub").await;

    let source = NativeAudioSource::new(AudioSourceOptions::default(), 48_000, 1, 1000);
    let track = LocalAudioTrack::create_audio_track("audio", RtcAudioSource::Native(source));
    pub_room
        .local_participant()
        .publish_track(LocalTrack::Audio(track), TrackPublishOptions::default())
        .await
        .unwrap();

    let (subscribed, remote_participant) = tokio::time::timeout(Duration::from_secs(10), async {
        while let Some(event) = sub_events.recv().await {
            if let RoomEvent::TrackSubscribed { track, participant, .. } = event {
                return (track, participant);
            }
        }
        panic!("room closed before TrackSubscribed");
    })
    .await
    .expect("timed out waiting for TrackSubscribed");

    let transceiver = subscribed.transceiver().expect("subscribed track has transceiver");
    let receiver = transceiver.receiver();
    let rtc_track = receiver.track().expect("receiver has track");
    let stream = receiver.streams().into_iter().next().expect("receiver has stream");

    // While the room is open, receiving a track for an absent participant must still log at ERROR.
    sub_room.inner.clone().handle_participant_disconnect(remote_participant);
    ROOM_ERRORS.lock().clear();
    sub_room.inner.handle_media_track(rtc_track.clone(), stream.clone(), transceiver.clone());
    assert!(
        ROOM_ERRORS
            .lock()
            .iter()
            .any(|msg| msg.contains("received track from an unknown participant")),
        "open room did not log unknown participant error: {:?}",
        *ROOM_ERRORS.lock()
    );

    // Model an in-flight MediaTrack delivered after RoomSession::close() drains remote_participants.
    ROOM_ERRORS.lock().clear();
    sub_room.inner.release_remote_participants();
    sub_room.inner.handle_media_track(rtc_track, stream, transceiver);
    assert!(
        ROOM_ERRORS.lock().is_empty(),
        "closing room logged unexpected errors: {:?}",
        *ROOM_ERRORS.lock()
    );

    sub_room.close().await.unwrap();
    pub_room.close().await.unwrap();
}

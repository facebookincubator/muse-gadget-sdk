/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

import Foundation
import MuseGadgetKit
import XCTest
@testable import MuseGadget

// MARK: - Test Doubles

private struct StubGuideProvider: PhoneGuideProviding {
    let result: Result<String, Error>

    func loadGuide() throws -> String {
        try result.get()
    }
}

private struct StubGuideError: Error {}

private struct StubHealthProvider: PhoneHealthProviding {
    let snapshot: PhoneHealthSnapshot

    func readHealth() async -> PhoneHealthSnapshot {
        snapshot
    }
}

private actor RecordingHapticPerformer: PhoneHapticPerforming {
    private(set) var styles: [PhoneHapticStyle] = []

    func trigger(style: PhoneHapticStyle) async {
        styles.append(style)
    }

    func recordedStyles() -> [PhoneHapticStyle] {
        styles
    }
}

private actor RecordingSpeechPerformer: PhoneSpeechPerforming {
    private(set) var requests: [PhoneSpeechRequest] = []
    private let failure: PhoneSpeechError?

    init(failure: PhoneSpeechError? = nil) {
        self.failure = failure
    }

    func speak(_ request: PhoneSpeechRequest) async throws {
        if let failure {
            throw failure
        }
        requests.append(request)
    }

    func recordedRequests() -> [PhoneSpeechRequest] {
        requests
    }
}

private actor SleepRecorder {
    private(set) var durationsNs: [UInt64] = []

    func record(_ nanoseconds: UInt64) {
        durationsNs.append(nanoseconds)
    }

    func recordedDurations() -> [UInt64] {
        durationsNs
    }
}

private struct StubAudioSessionError: Error {}

private final class RecordingAudioSessionConfigurator: PhoneAudioSessionConfiguring, @unchecked Sendable {
    private let lock = NSLock()
    private let shouldFailActivate: Bool
    private(set) var activateCount = 0
    private(set) var deactivateCount = 0

    init(shouldFailActivate: Bool = false) {
        self.shouldFailActivate = shouldFailActivate
    }

    func activateForSpeech() throws {
        lock.lock()
        activateCount += 1
        let fail = shouldFailActivate
        lock.unlock()
        if fail {
            throw StubAudioSessionError()
        }
    }

    func deactivateAfterSpeech() {
        lock.lock()
        deactivateCount += 1
        lock.unlock()
    }
}

// MARK: - PhoneCommandsTests

final class PhoneCommandsTests: XCTestCase {
    private func makeSubject(
        guideResult: Result<String, Error> = .success("# iPhone gadget\n\nTest guide."),
        healthSnapshot: PhoneHealthSnapshot = PhoneHealthSnapshot(
            batteryLevel: 0.74,
            batteryState: .charging,
            thermalState: .fair,
            lowPowerMode: false,
            iosVersion: "18.7.8",
            hardwareModel: "iPhone12,8",
            uptimeSeconds: 3600.5
        ),
        hapticPerformer: RecordingHapticPerformer = RecordingHapticPerformer(),
        speechPerformer: RecordingSpeechPerformer = RecordingSpeechPerformer(),
        sleepRecorder: SleepRecorder? = nil
    ) -> (
        commands: PhoneCommands,
        haptics: RecordingHapticPerformer,
        speech: RecordingSpeechPerformer
    ) {
        let commands = PhoneCommands(
            guideProvider: StubGuideProvider(result: guideResult),
            healthProvider: StubHealthProvider(snapshot: healthSnapshot),
            hapticPerformer: hapticPerformer,
            speechPerformer: speechPerformer,
            sleepNanoseconds: { nanoseconds in
                if let sleepRecorder {
                    await sleepRecorder.record(nanoseconds)
                }
            }
        )
        return (commands, hapticPerformer, speechPerformer)
    }

    func testCommandSpecsExcludeReservedNamesAndExposeExactlyFourCommands() {
        let (commands, _, _) = makeSubject()
        let names = Set(commands.commandSpecs.map(\.name))

        XCTAssertEqual(
            names,
            Set(["device.guide", "device.health", "device.haptic", "device.speak"])
        )
        XCTAssertTrue(names.isDisjoint(with: PhoneCommands.reservedCommandNames))

        for spec in commands.commandSpecs {
            XCTAssertFalse(spec.description.isEmpty)
            let wire = spec.wireRepresentation().objectValue
            XCTAssertNotNil(wire?["description"]?.stringValue)
            XCTAssertNotNil(wire?["required"]?.objectValue)
            XCTAssertNotNil(wire?["optional"]?.objectValue)
        }
    }

    func testUnknownCommandReturnsUnknownCommandError() async {
        let (commands, _, _) = makeSubject()
        let response = await commands.handleCommand(
            name: "device.buzz",
            params: [:],
            timeoutMs: nil
        )

        XCTAssertFalse(response.ok)
        XCTAssertEqual(response.errorCode, "unknown_command")
    }

    func testDeviceGuideReturnsMarkdownPayload() async {
        let (commands, _, _) = makeSubject(
            guideResult: .success("# iPhone gadget\n\nReady for commands.")
        )

        let response = await commands.handleCommand(
            name: PhoneCommands.guideCommand,
            params: [:],
            timeoutMs: 5_000
        )

        XCTAssertTrue(response.ok)
        XCTAssertEqual(response.payload["format"], .string("markdown"))
        XCTAssertEqual(
            response.payload["guide"],
            .string("# iPhone gadget\n\nReady for commands.")
        )
    }

    func testDeviceGuideRejectsEmptyOrOversizedOrFailingGuide() async {
        let (emptyCommands, _, _) = makeSubject(guideResult: .success(""))
        let emptyResponse = await emptyCommands.handleCommand(
            name: PhoneCommands.guideCommand,
            params: [:],
            timeoutMs: nil
        )
        XCTAssertFalse(emptyResponse.ok)
        XCTAssertEqual(emptyResponse.errorCode, "unavailable")

        let oversized = String(repeating: "a", count: PhoneCommands.maxGuideBytes + 1)
        let (oversizedCommands, _, _) = makeSubject(guideResult: .success(oversized))
        let oversizedResponse = await oversizedCommands.handleCommand(
            name: PhoneCommands.guideCommand,
            params: [:],
            timeoutMs: nil
        )
        XCTAssertFalse(oversizedResponse.ok)
        XCTAssertEqual(oversizedResponse.errorCode, "unavailable")

        let (failingCommands, _, _) = makeSubject(guideResult: .failure(StubGuideError()))
        let failingResponse = await failingCommands.handleCommand(
            name: PhoneCommands.guideCommand,
            params: [:],
            timeoutMs: nil
        )
        XCTAssertFalse(failingResponse.ok)
        XCTAssertEqual(failingResponse.errorCode, "unavailable")
    }

    func testDeviceHealthReturnsExpectedFields() async {
        let (commands, _, _) = makeSubject()
        let response = await commands.handleCommand(
            name: PhoneCommands.healthCommand,
            params: [:],
            timeoutMs: nil
        )

        XCTAssertTrue(response.ok)
        XCTAssertEqual(response.payload["battery_level"], .double(0.74))
        XCTAssertEqual(response.payload["battery_percent"], .int(74))
        XCTAssertEqual(response.payload["battery_state"], .string("charging"))
        XCTAssertEqual(response.payload["thermal_state"], .string("fair"))
        XCTAssertEqual(response.payload["low_power_mode"], .bool(false))
        XCTAssertEqual(response.payload["ios_version"], .string("18.7.8"))
        XCTAssertEqual(response.payload["hardware_model"], .string("iPhone12,8"))
        XCTAssertEqual(response.payload["uptime_seconds"], .double(3600.5))
    }

    func testDeviceHealthHandlesUnknownBatteryAsNull() async {
        let snapshot = PhoneHealthSnapshot(
            batteryLevel: nil,
            batteryState: .unknown,
            thermalState: .nominal,
            lowPowerMode: true,
            iosVersion: "26.6.1",
            hardwareModel: "iPhone15,3",
            uptimeSeconds: 120.0
        )
        let (commands, _, _) = makeSubject(healthSnapshot: snapshot)

        let response = await commands.handleCommand(
            name: PhoneCommands.healthCommand,
            params: [:],
            timeoutMs: nil
        )

        XCTAssertTrue(response.ok)
        XCTAssertEqual(response.payload["battery_level"], .null)
        XCTAssertEqual(response.payload["battery_percent"], .null)
        XCTAssertEqual(response.payload["battery_state"], .string("unknown"))
        XCTAssertEqual(response.payload["low_power_mode"], .bool(true))
    }

    func testDeviceHapticDefaultsToSingleMediumPulse() async {
        let sleepRecorder = SleepRecorder()
        let (commands, haptics, _) = makeSubject(sleepRecorder: sleepRecorder)

        let response = await commands.handleCommand(
            name: PhoneCommands.hapticCommand,
            params: [:],
            timeoutMs: nil
        )

        XCTAssertTrue(response.ok)
        XCTAssertEqual(response.payload["style"], .string("medium"))
        XCTAssertEqual(response.payload["count"], .int(1))
        XCTAssertEqual(response.payload["interval_ms"], .int(120))
        let styles = await haptics.recordedStyles()
        let sleeps = await sleepRecorder.recordedDurations()
        XCTAssertEqual(styles, [.medium])
        XCTAssertTrue(sleeps.isEmpty)
    }

    func testDeviceHapticRunsMultiplePulsesWithInterval() async {
        let sleepRecorder = SleepRecorder()
        let (commands, haptics, _) = makeSubject(sleepRecorder: sleepRecorder)

        let response = await commands.handleCommand(
            name: PhoneCommands.hapticCommand,
            params: [
                "style": .string("success"),
                "count": .int(3),
                "interval_ms": .int(250),
            ],
            timeoutMs: nil
        )

        XCTAssertTrue(response.ok)
        XCTAssertEqual(response.payload["style"], .string("success"))
        XCTAssertEqual(response.payload["count"], .int(3))
        XCTAssertEqual(response.payload["interval_ms"], .int(250))

        let styles = await haptics.recordedStyles()
        let sleeps = await sleepRecorder.recordedDurations()
        XCTAssertEqual(styles, [.success, .success, .success])
        XCTAssertEqual(sleeps, [250_000_000, 250_000_000])
    }

    func testDeviceHapticRejectsInvalidStyleCountIntervalAndTypes() async {
        let (commands, haptics, _) = makeSubject()

        let invalidCases: [[String: JSONValue]] = [
            ["style": .string("explode")],
            ["style": .int(1)],
            ["count": .int(0)],
            ["count": .int(6)],
            ["count": .double(2.0)],
            ["count": .bool(true)],
            ["interval_ms": .int(10)],
            ["interval_ms": .int(5000)],
            ["interval_ms": .string("120")],
        ]

        for params in invalidCases {
            let response = await commands.handleCommand(
                name: PhoneCommands.hapticCommand,
                params: params,
                timeoutMs: nil
            )
            XCTAssertFalse(response.ok, "Expected failure for params: \(params)")
            XCTAssertEqual(response.errorCode, "invalid_params")
        }

        let styles = await haptics.recordedStyles()
        XCTAssertTrue(styles.isEmpty)
    }

    func testDeviceSpeakSucceedsWithDefaultsAndCustomOptions() async {
        let (commands, _, speech) = makeSubject()

        let defaultResponse = await commands.handleCommand(
            name: PhoneCommands.speakCommand,
            params: ["text": .string("  Hello Muse  ")],
            timeoutMs: nil
        )
        XCTAssertTrue(defaultResponse.ok)
        XCTAssertEqual(defaultResponse.payload["spoken"], .bool(true))
        XCTAssertEqual(defaultResponse.payload["queued"], .bool(true))
        XCTAssertEqual(defaultResponse.payload["characters"], .int(10))
        XCTAssertEqual(defaultResponse.payload["interrupt"], .bool(true))
        XCTAssertEqual(defaultResponse.payload["language"], .null)

        let customResponse = await commands.handleCommand(
            name: PhoneCommands.speakCommand,
            params: [
                "text": .string("Battery ready"),
                "language": .string("en-US"),
                "rate": .double(0.6),
                "pitch": .double(1.2),
                "interrupt": .bool(false),
            ],
            timeoutMs: nil
        )
        XCTAssertTrue(customResponse.ok)
        XCTAssertEqual(customResponse.payload["language"], .string("en-US"))
        XCTAssertEqual(customResponse.payload["interrupt"], .bool(false))

        let requests = await speech.recordedRequests()
        XCTAssertEqual(requests.count, 2)
        XCTAssertEqual(requests[0].text, "Hello Muse")
        XCTAssertNil(requests[0].language)
        XCTAssertTrue(requests[0].interrupt)
        XCTAssertEqual(requests[1].text, "Battery ready")
        XCTAssertEqual(requests[1].language, "en-US")
        XCTAssertEqual(requests[1].rate, 0.6, accuracy: 0.001)
        XCTAssertEqual(requests[1].pitch, 1.2, accuracy: 0.001)
        XCTAssertFalse(requests[1].interrupt)
    }

    func testDeviceSpeakValidatesParametersAndSurfacesSpeechErrors() async {
        let (commands, _, speech) = makeSubject()

        let invalidCases: [[String: JSONValue]] = [
            [:],
            ["text": .null],
            ["text": .string("   ")],
            ["text": .int(42)],
            ["text": .string(String(repeating: "x", count: PhoneCommands.maxSpeakCharacters + 1))],
            ["text": .string("Hello"), "language": .string(" ")],
            ["text": .string("Hello"), "language": .int(1)],
            ["text": .string("Hello"), "rate": .double(-0.1)],
            ["text": .string("Hello"), "rate": .double(1.5)],
            ["text": .string("Hello"), "rate": .bool(true)],
            ["text": .string("Hello"), "pitch": .double(0.4)],
            ["text": .string("Hello"), "pitch": .double(2.1)],
            ["text": .string("Hello"), "interrupt": .string("true")],
        ]

        for params in invalidCases {
            let response = await commands.handleCommand(
                name: PhoneCommands.speakCommand,
                params: params,
                timeoutMs: nil
            )
            XCTAssertFalse(response.ok, "Expected failure for params: \(params)")
            XCTAssertEqual(response.errorCode, "invalid_params")
        }

        let requests = await speech.recordedRequests()
        XCTAssertTrue(requests.isEmpty)

        let unsupportedSpeech = RecordingSpeechPerformer(failure: .unsupportedLanguage("zz-ZZ"))
        let (langCommands, _, _) = makeSubject(speechPerformer: unsupportedSpeech)
        let langResponse = await langCommands.handleCommand(
            name: PhoneCommands.speakCommand,
            params: ["text": .string("Hello"), "language": .string("zz-ZZ")],
            timeoutMs: nil
        )
        XCTAssertFalse(langResponse.ok)
        XCTAssertEqual(langResponse.errorCode, "invalid_params")

        let failingSpeech = RecordingSpeechPerformer(failure: .synthesisFailed("Audio engine unavailable."))
        let (failCommands, _, _) = makeSubject(speechPerformer: failingSpeech)
        let failResponse = await failCommands.handleCommand(
            name: PhoneCommands.speakCommand,
            params: ["text": .string("Hello")],
            timeoutMs: nil
        )
        XCTAssertFalse(failResponse.ok)
        XCTAssertEqual(failResponse.errorCode, "speech_failed")
        XCTAssertEqual(failResponse.errorMessage, "Audio engine unavailable.")
    }

    func testSystemHealthProviderReadsValidSnapshotOnSimulator() async {
        let provider = SystemPhoneHealthProvider()
        let snapshot = await provider.readHealth()

        XCTAssertFalse(snapshot.iosVersion.isEmpty)
        XCTAssertFalse(snapshot.hardwareModel.isEmpty)
        XCTAssertGreaterThanOrEqual(snapshot.uptimeSeconds, 0.0)
        if let level = snapshot.batteryLevel {
            XCTAssertGreaterThanOrEqual(level, 0.0)
            XCTAssertLessThanOrEqual(level, 1.0)
        }
    }

    func testBundledGuideProviderLoadsValidMarkdownGuide() async {
        let commands = PhoneCommands(
            guideProvider: BundledPhoneGuideProvider(),
            healthProvider: StubHealthProvider(
                snapshot: PhoneHealthSnapshot(
                    batteryLevel: 0.5,
                    batteryState: .unplugged,
                    thermalState: .nominal,
                    lowPowerMode: false,
                    iosVersion: "18.0",
                    hardwareModel: "arm64",
                    uptimeSeconds: 10.0
                )
            ),
            hapticPerformer: RecordingHapticPerformer(),
            speechPerformer: RecordingSpeechPerformer()
        )

        let response = await commands.handleCommand(
            name: PhoneCommands.guideCommand,
            params: [:],
            timeoutMs: nil
        )

        XCTAssertTrue(response.ok)
        XCTAssertEqual(response.payload["format"], .string("markdown"))
        let guide = response.payload["guide"]?.stringValue ?? ""
        XCTAssertTrue(guide.hasPrefix("# "))
        XCTAssertLessThanOrEqual(guide.utf8.count, DeviceGuide.maxRepositoryBytes)
    }

    func testDeviceHapticReturnsCancelledWhenSleepThrowsCancellationError() async {
        let haptics = RecordingHapticPerformer()
        let commands = PhoneCommands(
            guideProvider: StubGuideProvider(result: .success("# iPhone gadget\n\nGuide.")),
            healthProvider: StubHealthProvider(
                snapshot: PhoneHealthSnapshot(
                    batteryLevel: 0.5,
                    batteryState: .unplugged,
                    thermalState: .nominal,
                    lowPowerMode: false,
                    iosVersion: "18.0",
                    hardwareModel: "arm64",
                    uptimeSeconds: 10.0
                )
            ),
            hapticPerformer: haptics,
            speechPerformer: RecordingSpeechPerformer(),
            sleepNanoseconds: { _ in throw CancellationError() }
        )

        let response = await commands.handleCommand(
            name: PhoneCommands.hapticCommand,
            params: ["style": .string("light"), "count": .int(3), "interval_ms": .int(100)],
            timeoutMs: nil
        )

        XCTAssertFalse(response.ok)
        XCTAssertEqual(response.errorCode, "cancelled")
        let styles = await haptics.recordedStyles()
        XCTAssertEqual(styles, [.light])
    }

    @MainActor
    func testSystemSpeechPerformerSurfacesAudioSessionActivationFailure() async {
        let audioSession = RecordingAudioSessionConfigurator(shouldFailActivate: true)
        let performer = SystemPhoneSpeechPerformer(
            audioSession: audioSession,
            voiceResolver: { _ in nil },
            postStopDelayNanoseconds: 0
        )
        let commands = PhoneCommands(
            guideProvider: StubGuideProvider(result: .success("# iPhone gadget\n\nGuide.")),
            healthProvider: StubHealthProvider(
                snapshot: PhoneHealthSnapshot(
                    batteryLevel: 0.5,
                    batteryState: .unplugged,
                    thermalState: .nominal,
                    lowPowerMode: false,
                    iosVersion: "18.7.8",
                    hardwareModel: "iPhone12,8",
                    uptimeSeconds: 10.0
                )
            ),
            hapticPerformer: RecordingHapticPerformer(),
            speechPerformer: performer
        )

        let response = await commands.handleCommand(
            name: PhoneCommands.speakCommand,
            params: ["text": .string("Audio check")],
            timeoutMs: nil
        )

        XCTAssertFalse(response.ok)
        XCTAssertEqual(response.errorCode, "speech_failed")
        XCTAssertEqual(audioSession.activateCount, 1)
    }

    @MainActor
    func testSystemSpeechPerformerRejectsUnsupportedLanguageBeforeActivatingAudioSession() async {
        let audioSession = RecordingAudioSessionConfigurator(shouldFailActivate: false)
        let performer = SystemPhoneSpeechPerformer(
            audioSession: audioSession,
            voiceResolver: { language in
                if let language {
                    throw PhoneSpeechError.unsupportedLanguage(language)
                }
                return nil
            },
            postStopDelayNanoseconds: 0
        )

        do {
            try await performer.speak(
                PhoneSpeechRequest(
                    text: "Hello",
                    language: "zz-ZZ",
                    rate: 0.5,
                    pitch: 1.0,
                    interrupt: true
                )
            )
            XCTFail("Expected unsupportedLanguage error")
        } catch let error as PhoneSpeechError {
            XCTAssertEqual(error, .unsupportedLanguage("zz-ZZ"))
        } catch {
            XCTFail("Unexpected error: \(error)")
        }
        XCTAssertEqual(audioSession.activateCount, 0)
    }
}

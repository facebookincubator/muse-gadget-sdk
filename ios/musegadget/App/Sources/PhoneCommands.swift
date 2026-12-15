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

import AVFoundation
import Foundation
import MuseGadgetKit
import UIKit

// MARK: - Device Health Model

/// Battery charging states reported by `device.health`.
public enum PhoneBatteryState: String, Equatable, Sendable {
    case unknown
    case unplugged
    case charging
    case full
}

/// Thermal states reported by `device.health`.
public enum PhoneThermalState: String, Equatable, Sendable {
    case nominal
    case fair
    case serious
    case critical
}

/// Snapshot of zero-permission iPhone hardware and system status.
public struct PhoneHealthSnapshot: Equatable, Sendable {
    public let batteryLevel: Double?
    public let batteryState: PhoneBatteryState
    public let thermalState: PhoneThermalState
    public let lowPowerMode: Bool
    public let iosVersion: String
    public let hardwareModel: String
    public let uptimeSeconds: Double

    public init(
        batteryLevel: Double?,
        batteryState: PhoneBatteryState,
        thermalState: PhoneThermalState,
        lowPowerMode: Bool,
        iosVersion: String,
        hardwareModel: String,
        uptimeSeconds: Double
    ) {
        self.batteryLevel = batteryLevel
        self.batteryState = batteryState
        self.thermalState = thermalState
        self.lowPowerMode = lowPowerMode
        self.iosVersion = iosVersion
        self.hardwareModel = hardwareModel
        self.uptimeSeconds = uptimeSeconds
    }
}

// MARK: - Haptic & Speech Models

/// Tactile feedback styles supported by `device.haptic`.
public enum PhoneHapticStyle: String, CaseIterable, Equatable, Sendable {
    case light
    case medium
    case heavy
    case soft
    case rigid
    case success
    case warning
    case error
    case selection
}

/// Validated parameters passed to a speech synthesis performer.
public struct PhoneSpeechRequest: Equatable, Sendable {
    public let text: String
    public let language: String?
    public let rate: Float
    public let pitch: Float
    public let interrupt: Bool

    public init(
        text: String,
        language: String?,
        rate: Float,
        pitch: Float,
        interrupt: Bool
    ) {
        self.text = text
        self.language = language
        self.rate = rate
        self.pitch = pitch
        self.interrupt = interrupt
    }
}

/// Errors thrown by a speech synthesis performer.
public enum PhoneSpeechError: Error, Equatable, Sendable {
    case unsupportedLanguage(String)
    case synthesisFailed(String)
}

// MARK: - Injectable Hardware Probes

/// Provides the Markdown device guide text for `device.guide`.
public protocol PhoneGuideProviding: Sendable {
    func loadGuide() throws -> String
}

/// Reads battery, thermal, power, version, model, and uptime values for `device.health`.
public protocol PhoneHealthProviding: Sendable {
    func readHealth() async -> PhoneHealthSnapshot
}

/// Triggers haptic pulses for `device.haptic`.
public protocol PhoneHapticPerforming: Sendable {
    func trigger(style: PhoneHapticStyle) async
}

/// Speaks synthesized utterances for `device.speak`.
public protocol PhoneSpeechPerforming: Sendable {
    func speak(_ request: PhoneSpeechRequest) async throws
}

/// Activates and deactivates the iOS audio session around speech playback.
public protocol PhoneAudioSessionConfiguring: Sendable {
    func activateForSpeech() throws
    func deactivateAfterSpeech()
}

// MARK: - Default System Implementations

/// Loads the bundled iPhone usage guide from MuseGadgetKit.
public struct BundledPhoneGuideProvider: PhoneGuideProviding {
    public init() {}

    public func loadGuide() throws -> String {
        try DeviceGuide.loadBundledGuide()
    }
}

/// Loads the device guide through a caller-supplied closure.
public struct ClosurePhoneGuideProvider: PhoneGuideProviding {
    private let loader: @Sendable () throws -> String

    public init(_ loader: @escaping @Sendable () throws -> String) {
        self.loader = loader
    }

    public func loadGuide() throws -> String {
        try loader()
    }
}

/// Reads live iPhone health metrics from UIKit, ProcessInfo, and POSIX uname.
public struct SystemPhoneHealthProvider: PhoneHealthProviding {
    public init() {}

    public func readHealth() async -> PhoneHealthSnapshot {
        let deviceSnapshot = await MainActor.run { () -> (Double?, PhoneBatteryState, String) in
            let device = UIDevice.current
            if !device.isBatteryMonitoringEnabled {
                device.isBatteryMonitoringEnabled = true
            }
            let rawLevel = Double(device.batteryLevel)
            let level: Double? = rawLevel >= 0.0 ? min(max(rawLevel, 0.0), 1.0) : nil
            let state: PhoneBatteryState
            switch device.batteryState {
            case .unplugged:
                state = .unplugged
            case .charging:
                state = .charging
            case .full:
                state = .full
            case .unknown:
                state = .unknown
            @unknown default:
                state = .unknown
            }
            return (level, state, device.systemVersion)
        }

        let processInfo = ProcessInfo.processInfo
        let thermalState: PhoneThermalState
        switch processInfo.thermalState {
        case .nominal:
            thermalState = .nominal
        case .fair:
            thermalState = .fair
        case .serious:
            thermalState = .serious
        case .critical:
            thermalState = .critical
        @unknown default:
            thermalState = .nominal
        }

        return PhoneHealthSnapshot(
            batteryLevel: deviceSnapshot.0,
            batteryState: deviceSnapshot.1,
            thermalState: thermalState,
            lowPowerMode: processInfo.isLowPowerModeEnabled,
            iosVersion: deviceSnapshot.2,
            hardwareModel: Self.hardwareModelIdentifier(),
            uptimeSeconds: processInfo.systemUptime
        )
    }

    /// Reads the kernel machine identifier such as `iPhone15,3`.
    public static func hardwareModelIdentifier() -> String {
        var systemInfo = utsname()
        uname(&systemInfo)
        let bytes = Mirror(reflecting: systemInfo.machine).children.compactMap { child -> UInt8? in
            guard let value = child.value as? Int8, value != 0 else { return nil }
            return UInt8(bitPattern: value)
        }
        return String(decoding: bytes, as: UTF8.self)
    }
}

/// Triggers haptic feedback through UIKit feedback generators.
public struct SystemPhoneHapticPerformer: PhoneHapticPerforming {
    public init() {}

    public func trigger(style: PhoneHapticStyle) async {
        await MainActor.run {
            switch style {
            case .light:
                let generator = UIImpactFeedbackGenerator(style: .light)
                generator.prepare()
                generator.impactOccurred()
            case .medium:
                let generator = UIImpactFeedbackGenerator(style: .medium)
                generator.prepare()
                generator.impactOccurred()
            case .heavy:
                let generator = UIImpactFeedbackGenerator(style: .heavy)
                generator.prepare()
                generator.impactOccurred()
            case .soft:
                let generator = UIImpactFeedbackGenerator(style: .soft)
                generator.prepare()
                generator.impactOccurred()
            case .rigid:
                let generator = UIImpactFeedbackGenerator(style: .rigid)
                generator.prepare()
                generator.impactOccurred()
            case .success:
                let generator = UINotificationFeedbackGenerator()
                generator.prepare()
                generator.notificationOccurred(.success)
            case .warning:
                let generator = UINotificationFeedbackGenerator()
                generator.prepare()
                generator.notificationOccurred(.warning)
            case .error:
                let generator = UINotificationFeedbackGenerator()
                generator.prepare()
                generator.notificationOccurred(.error)
            case .selection:
                let generator = UISelectionFeedbackGenerator()
                generator.prepare()
                generator.selectionChanged()
            }
        }
    }
}

/// Configures `AVAudioSession` for spoken playback even when the hardware mute switch is on.
public struct SystemPhoneAudioSessionConfigurator: PhoneAudioSessionConfiguring {
    public init() {}

    public func activateForSpeech() throws {
        let session = AVAudioSession.sharedInstance()
        try session.setCategory(
            .playback,
            mode: .spokenAudio,
            options: [.duckOthers, .mixWithOthers]
        )
        try session.setActive(true)
    }

    public func deactivateAfterSpeech() {
        let session = AVAudioSession.sharedInstance()
        try? session.setActive(false, options: [.notifyOthersOnDeactivation])
    }
}

/// Queues spoken utterances through a retained `AVSpeechSynthesizer` on the main actor.
@MainActor
public final class SystemPhoneSpeechPerformer: NSObject, PhoneSpeechPerforming, AVSpeechSynthesizerDelegate {
    private let synthesizer = AVSpeechSynthesizer()
    private let audioSession: any PhoneAudioSessionConfiguring
    private let voiceResolver: @MainActor (String?) throws -> AVSpeechSynthesisVoice?
    private let postStopDelayNanoseconds: UInt64
    private var pendingUtterances: Set<ObjectIdentifier> = []

    public init(
        audioSession: any PhoneAudioSessionConfiguring = SystemPhoneAudioSessionConfigurator(),
        voiceResolver: (@MainActor (String?) throws -> AVSpeechSynthesisVoice?)? = nil,
        postStopDelayNanoseconds: UInt64 = 50_000_000
    ) {
        self.audioSession = audioSession
        self.voiceResolver = voiceResolver ?? Self.defaultVoice(for:)
        self.postStopDelayNanoseconds = postStopDelayNanoseconds
        super.init()
        synthesizer.delegate = self
        synthesizer.usesApplicationAudioSession = true
    }

    public func speak(_ request: PhoneSpeechRequest) async throws {
        let resolvedVoice = try voiceResolver(request.language)

        if request.interrupt, synthesizer.isSpeaking || synthesizer.isPaused {
            pendingUtterances.removeAll()
            synthesizer.stopSpeaking(at: .immediate)
            if postStopDelayNanoseconds > 0 {
                try? await Task.sleep(nanoseconds: postStopDelayNanoseconds)
            }
        }

        do {
            try audioSession.activateForSpeech()
        } catch {
            throw PhoneSpeechError.synthesisFailed(
                "Unable to activate iOS audio session for speech playback."
            )
        }

        let utterance = AVSpeechUtterance(string: request.text)
        utterance.voice = resolvedVoice
        utterance.rate = request.rate
        utterance.pitchMultiplier = request.pitch
        utterance.volume = 1.0
        pendingUtterances.insert(ObjectIdentifier(utterance))
        synthesizer.speak(utterance)
    }

    /// Resolves an explicit speech voice so iOS does not rely on Assistant fallback lookups.
    public static func defaultVoice(for language: String?) throws -> AVSpeechSynthesisVoice? {
        if let language {
            if let exact = AVSpeechSynthesisVoice(language: language) {
                return exact
            }
            let normalized = language.lowercased()
            if let matched = AVSpeechSynthesisVoice.speechVoices().first(where: {
                $0.language.lowercased() == normalized
            }) {
                return matched
            }
            throw PhoneSpeechError.unsupportedLanguage(language)
        }

        let preferredCode = AVSpeechSynthesisVoice.currentLanguageCode()
        if let preferred = AVSpeechSynthesisVoice(language: preferredCode) {
            return preferred
        }
        if let english = AVSpeechSynthesisVoice(language: "en-US") {
            return english
        }
        return AVSpeechSynthesisVoice.speechVoices().first
    }

    private func handleUtteranceEnded(_ utteranceID: ObjectIdentifier) {
        guard pendingUtterances.remove(utteranceID) != nil else { return }
        if pendingUtterances.isEmpty, !synthesizer.isSpeaking {
            audioSession.deactivateAfterSpeech()
        }
    }

    public nonisolated func speechSynthesizer(
        _ synthesizer: AVSpeechSynthesizer,
        didFinish utterance: AVSpeechUtterance
    ) {
        let utteranceID = ObjectIdentifier(utterance)
        Task { @MainActor [weak self] in
            self?.handleUtteranceEnded(utteranceID)
        }
    }

    public nonisolated func speechSynthesizer(
        _ synthesizer: AVSpeechSynthesizer,
        didCancel utterance: AVSpeechUtterance
    ) {
        let utteranceID = ObjectIdentifier(utterance)
        Task { @MainActor [weak self] in
            self?.handleUtteranceEnded(utteranceID)
        }
    }
}

// MARK: - PhoneCommands

/// Executes the zero-permission MVP gadget commands for Muse on iOS.
public final class PhoneCommands: GadgetCommandHandler, Sendable {
    public static let guideCommand = "device.guide"
    public static let healthCommand = "device.health"
    public static let hapticCommand = "device.haptic"
    public static let speakCommand = "device.speak"

    /// Reserved names that iOS gadget commands must not register.
    public static let reservedCommandNames: Set<String> = [
        "device.status",
        "device.ota",
        "device.buzz",
    ]

    public static let maxGuideBytes = 4096
    public static let minHapticCount = 1
    public static let maxHapticCount = 5
    public static let minHapticIntervalMs = 40
    public static let maxHapticIntervalMs = 1000
    public static let defaultHapticIntervalMs = 120
    public static let maxSpeakCharacters = 1000
    public static let minSpeechRate = Double(AVSpeechUtteranceMinimumSpeechRate)
    public static let maxSpeechRate = Double(AVSpeechUtteranceMaximumSpeechRate)
    public static let defaultSpeechRate = Double(AVSpeechUtteranceDefaultSpeechRate)
    public static let minSpeechPitch = 0.5
    public static let maxSpeechPitch = 2.0
    public static let defaultSpeechPitch = 1.0

    private let guideProvider: any PhoneGuideProviding
    private let healthProvider: any PhoneHealthProviding
    private let hapticPerformer: any PhoneHapticPerforming
    private let speechPerformer: any PhoneSpeechPerforming
    private let sleepNanoseconds: @Sendable (UInt64) async throws -> Void

    public let commandSpecs: [GadgetCommandSpec]

    public init(
        guideProvider: any PhoneGuideProviding = BundledPhoneGuideProvider(),
        healthProvider: any PhoneHealthProviding = SystemPhoneHealthProvider(),
        hapticPerformer: any PhoneHapticPerforming = SystemPhoneHapticPerformer(),
        speechPerformer: any PhoneSpeechPerforming,
        sleepNanoseconds: @escaping @Sendable (UInt64) async throws -> Void = { try await Task.sleep(nanoseconds: $0) }
    ) {
        self.guideProvider = guideProvider
        self.healthProvider = healthProvider
        self.hapticPerformer = hapticPerformer
        self.speechPerformer = speechPerformer
        self.sleepNanoseconds = sleepNanoseconds
        self.commandSpecs = Self.makeCommandSpecs()
    }

    /// Builds the command specifications registered in `link.register`.
    public static func makeCommandSpecs() -> [GadgetCommandSpec] {
        [
            GadgetCommandSpec(
                name: guideCommand,
                description: "Return the Markdown usage guide for this iPhone gadget.",
                required: [:],
                optional: [:],
                timeoutMs: 5_000
            ),
            GadgetCommandSpec(
                name: healthCommand,
                description: "Return battery, thermal, low-power mode, iOS version, hardware model, and uptime status.",
                required: [:],
                optional: [:],
                timeoutMs: 5_000
            ),
            GadgetCommandSpec(
                name: hapticCommand,
                description: "Trigger tactile haptic feedback on the iPhone.",
                required: [:],
                optional: [
                    "style": GadgetCommandParam(
                        type: .string,
                        description: "Feedback style: light, medium, heavy, soft, rigid, success, warning, error, or selection. Default is medium."
                    ),
                    "count": GadgetCommandParam(
                        type: .integer,
                        description: "Pulse count from 1 to 5. Default is 1."
                    ),
                    "interval_ms": GadgetCommandParam(
                        type: .integer,
                        description: "Delay between pulses in milliseconds from 40 to 1000. Default is 120."
                    ),
                ],
                timeoutMs: 10_000
            ),
            GadgetCommandSpec(
                name: speakCommand,
                description: "Speak text aloud through the iPhone speaker using iOS speech synthesis. Returns once speech is queued.",
                required: [
                    "text": GadgetCommandParam(
                        type: .string,
                        description: "Non-empty text to speak, up to 1000 characters."
                    ),
                ],
                optional: [
                    "language": GadgetCommandParam(
                        type: .string,
                        description: "Optional BCP-47 language tag such as en-US."
                    ),
                    "rate": GadgetCommandParam(
                        type: .number,
                        description: "Speech rate from 0.0 to 1.0 (0.5 is normal speed). Default is 0.5."
                    ),
                    "pitch": GadgetCommandParam(
                        type: .number,
                        description: "Pitch multiplier from 0.5 to 2.0. Default is 1.0."
                    ),
                    "interrupt": GadgetCommandParam(
                        type: .boolean,
                        description: "Stop current speech before speaking. Default is true."
                    ),
                ],
                timeoutMs: 15_000
            ),
        ]
    }

    public func handleCommand(
        name: String,
        params: [String: JSONValue],
        timeoutMs: Int?
    ) async -> GadgetCommandResponse {
        _ = timeoutMs
        guard let spec = commandSpecs.first(where: { $0.name == name }) else {
            return .failure(code: "unknown_command", message: "Unknown command: \(name).")
        }

        if let validationError = Self.validateParams(params, against: spec) {
            return .failure(code: validationError.code, message: validationError.message)
        }

        switch name {
        case Self.guideCommand:
            return handleGuide()
        case Self.healthCommand:
            return await handleHealth()
        case Self.hapticCommand:
            return await handleHaptic(params: params)
        case Self.speakCommand:
            return await handleSpeak(params: params)
        default:
            return .failure(code: "unknown_command", message: "Unknown command: \(name).")
        }
    }

    /// Validates required keys and JSON types against a command specification.
    public static func validateParams(
        _ params: [String: JSONValue],
        against spec: GadgetCommandSpec
    ) -> GadgetCommandError? {
        for (key, paramSpec) in spec.required {
            guard let value = params[key], value != .null else {
                return GadgetCommandError(
                    code: "invalid_params",
                    message: "Missing required parameter '\(key)'."
                )
            }
            if !matchesType(value, expected: paramSpec.type) {
                return GadgetCommandError(
                    code: "invalid_params",
                    message: "Parameter '\(key)' must have type \(paramSpec.type.rawValue)."
                )
            }
        }

        for (key, paramSpec) in spec.optional {
            guard let value = params[key], value != .null else {
                continue
            }
            if !matchesType(value, expected: paramSpec.type) {
                return GadgetCommandError(
                    code: "invalid_params",
                    message: "Parameter '\(key)' must have type \(paramSpec.type.rawValue)."
                )
            }
        }

        return nil
    }

    private static func matchesType(_ value: JSONValue, expected: GadgetCommandParamType) -> Bool {
        switch (expected, value) {
        case (.string, .string):
            return true
        case (.integer, .int):
            return true
        case (.number, .int):
            return true
        case (.number, .double(let d)):
            return d.isFinite
        case (.boolean, .bool):
            return true
        case (.object, .object):
            return true
        case (.array, .array):
            return true
        default:
            return false
        }
    }

    // MARK: - Command Handlers

    private func handleGuide() -> GadgetCommandResponse {
        do {
            let guide = try DeviceGuide.validateCustomGuide(try guideProvider.loadGuide())
            return .success(DeviceGuide.payload(for: guide))
        } catch {
            return .failure(
                code: "unavailable",
                message: "Unable to load device guide."
            )
        }
    }

    private func handleHealth() async -> GadgetCommandResponse {
        let snapshot = await healthProvider.readHealth()
        let batteryLevelValue: JSONValue
        let batteryPercentValue: JSONValue
        if let level = snapshot.batteryLevel {
            let clamped = min(max(level, 0.0), 1.0)
            batteryLevelValue = .double(clamped)
            batteryPercentValue = .int(Int64((clamped * 100.0).rounded()))
        } else {
            batteryLevelValue = .null
            batteryPercentValue = .null
        }

        return .success([
            "battery_level": batteryLevelValue,
            "battery_percent": batteryPercentValue,
            "battery_state": .string(snapshot.batteryState.rawValue),
            "thermal_state": .string(snapshot.thermalState.rawValue),
            "low_power_mode": .bool(snapshot.lowPowerMode),
            "ios_version": .string(snapshot.iosVersion),
            "hardware_model": .string(snapshot.hardwareModel),
            "uptime_seconds": .double(max(0.0, snapshot.uptimeSeconds)),
        ])
    }

    private func handleHaptic(params: [String: JSONValue]) async -> GadgetCommandResponse {
        let style: PhoneHapticStyle
        if let rawStyle = params["style"]?.stringValue {
            guard let parsed = PhoneHapticStyle(rawValue: rawStyle.lowercased()) else {
                let allowed = PhoneHapticStyle.allCases.map(\.rawValue).joined(separator: ", ")
                return .failure(
                    code: "invalid_params",
                    message: "Unsupported haptic style '\(rawStyle)'. Use one of: \(allowed)."
                )
            }
            style = parsed
        } else {
            style = .medium
        }

        let count: Int
        if let rawCount = params["count"]?.int64Value {
            guard rawCount >= Int64(Self.minHapticCount), rawCount <= Int64(Self.maxHapticCount) else {
                return .failure(
                    code: "invalid_params",
                    message: "Parameter 'count' must be between \(Self.minHapticCount) and \(Self.maxHapticCount)."
                )
            }
            count = Int(rawCount)
        } else {
            count = 1
        }

        let intervalMs: Int
        if let rawInterval = params["interval_ms"]?.int64Value {
            guard rawInterval >= Int64(Self.minHapticIntervalMs),
                  rawInterval <= Int64(Self.maxHapticIntervalMs)
            else {
                return .failure(
                    code: "invalid_params",
                    message: "Parameter 'interval_ms' must be between \(Self.minHapticIntervalMs) and \(Self.maxHapticIntervalMs)."
                )
            }
            intervalMs = Int(rawInterval)
        } else {
            intervalMs = Self.defaultHapticIntervalMs
        }

        for pulseIndex in 0..<count {
            if Task.isCancelled {
                return .failure(code: "cancelled", message: "Haptic command was cancelled.")
            }
            await hapticPerformer.trigger(style: style)
            if pulseIndex + 1 < count {
                do {
                    try await sleepNanoseconds(UInt64(intervalMs) * 1_000_000)
                } catch {
                    return .failure(code: "cancelled", message: "Haptic command was cancelled.")
                }
            }
        }

        return .success([
            "style": .string(style.rawValue),
            "count": .int(Int64(count)),
            "interval_ms": .int(Int64(intervalMs)),
        ])
    }

    private func handleSpeak(params: [String: JSONValue]) async -> GadgetCommandResponse {
        guard let rawText = params["text"]?.stringValue else {
            return .failure(code: "invalid_params", message: "Missing required parameter 'text'.")
        }
        let text = rawText.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !text.isEmpty else {
            return .failure(code: "invalid_params", message: "Parameter 'text' must not be empty.")
        }
        guard text.count <= Self.maxSpeakCharacters else {
            return .failure(
                code: "invalid_params",
                message: "Parameter 'text' exceeds the \(Self.maxSpeakCharacters) character limit."
            )
        }

        var language: String?
        if let rawLanguage = params["language"]?.stringValue {
            let trimmed = rawLanguage.trimmingCharacters(in: .whitespacesAndNewlines)
            guard !trimmed.isEmpty, trimmed.count <= 32 else {
                return .failure(code: "invalid_params", message: "Parameter 'language' must be a valid BCP-47 tag.")
            }
            language = trimmed
        }

        let rate: Double
        if let rawRate = params["rate"]?.doubleValue {
            guard rawRate.isFinite, rawRate >= Self.minSpeechRate, rawRate <= Self.maxSpeechRate else {
                return .failure(
                    code: "invalid_params",
                    message: "Parameter 'rate' must be between \(Self.minSpeechRate) and \(Self.maxSpeechRate)."
                )
            }
            rate = rawRate
        } else {
            rate = Self.defaultSpeechRate
        }

        let pitch: Double
        if let rawPitch = params["pitch"]?.doubleValue {
            guard rawPitch.isFinite, rawPitch >= Self.minSpeechPitch, rawPitch <= Self.maxSpeechPitch else {
                return .failure(
                    code: "invalid_params",
                    message: "Parameter 'pitch' must be between \(Self.minSpeechPitch) and \(Self.maxSpeechPitch)."
                )
            }
            pitch = rawPitch
        } else {
            pitch = Self.defaultSpeechPitch
        }

        let interrupt = params["interrupt"]?.boolValue ?? true

        let request = PhoneSpeechRequest(
            text: text,
            language: language,
            rate: Float(rate),
            pitch: Float(pitch),
            interrupt: interrupt
        )

        do {
            try await speechPerformer.speak(request)
            return .success([
                "spoken": .bool(true),
                "queued": .bool(true),
                "characters": .int(Int64(text.count)),
                "language": language.map(JSONValue.string) ?? .null,
                "rate": .double(rate),
                "pitch": .double(pitch),
                "interrupt": .bool(interrupt),
            ])
        } catch let error as PhoneSpeechError {
            switch error {
            case .unsupportedLanguage(let code):
                return .failure(
                    code: "invalid_params",
                    message: "Unsupported speech language '\(code)'."
                )
            case .synthesisFailed(let reason):
                return .failure(code: "speech_failed", message: reason)
            }
        } catch {
            return .failure(code: "speech_failed", message: "Speech synthesis failed.")
        }
    }
}

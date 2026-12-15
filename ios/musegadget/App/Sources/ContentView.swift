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

import MuseGadgetKit
import SwiftUI

/// Main control screen for pairing, session state, SDK token management, and redacted logs.
struct ContentView: View {
    @ObservedObject var viewModel: GadgetViewModel
    @State private var showUnpairConfirmation = false
    @FocusState private var isTokenFieldFocused: Bool

    private static let timeFormatter: DateFormatter = {
        let formatter = DateFormatter()
        formatter.dateFormat = "HH:mm:ss"
        return formatter
    }()

    private var hasTrimmedTokenInput: Bool {
        !viewModel.sdkTokenInput.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
    }

    var body: some View {
        NavigationStack {
            List {
                statusSection
                pairingSection
                sdkTokenSection
                commandsSection
                activityLogSection
            }
            .listStyle(.insetGrouped)
            .scrollDismissesKeyboard(.interactively)
            .navigationTitle("Muse Gadget")
            .confirmationDialog(
                "Unpair this iPhone?",
                isPresented: $showUnpairConfirmation,
                titleVisibility: .visible
            ) {
                Button("Unpair", role: .destructive) {
                    isTokenFieldFocused = false
                    viewModel.unpair()
                }
                Button("Cancel", role: .cancel) {}
            } message: {
                Text("This clears stored pairing credentials from the iOS Keychain and closes the active Link session.")
            }
        }
    }

    // MARK: - Sections

    private var statusSection: some View {
        Section {
            HStack(spacing: 12) {
                Image(systemName: statusIconName)
                    .font(.title2)
                    .foregroundStyle(statusColor)
                    .accessibilityHidden(true)

                VStack(alignment: .leading, spacing: 2) {
                    Text(viewModel.status.title)
                        .font(.headline)
                    Text(viewModel.statusSubtitle)
                        .font(.subheadline)
                        .foregroundStyle(.secondary)
                }

                Spacer(minLength: 8)

                if viewModel.status.isBusy {
                    ProgressView()
                        .controlSize(.regular)
                        .frame(width: 20, height: 20)
                }
            }
            .padding(.vertical, 4)

            LabeledContent("Bluetooth Name", value: viewModel.bleName)
                .font(.subheadline)
                .lineLimit(1)
            LabeledContent("Node ID", value: viewModel.nodeID)
                .font(.subheadline)
                .lineLimit(1)

            if let museDisplayName = viewModel.museDisplayName, !museDisplayName.isEmpty {
                LabeledContent("Muse", value: museDisplayName)
                    .font(.subheadline)
                    .lineLimit(1)
            }

            if let activeVMName = viewModel.activeVMName, !activeVMName.isEmpty {
                LabeledContent("Muse VM", value: activeVMName)
                    .font(.subheadline)
                    .lineLimit(1)
            }

            if viewModel.bluetoothState == .poweredOff
                || viewModel.bluetoothState == .unauthorized
                || viewModel.bluetoothState == .unsupported
            {
                Label(
                    "Bluetooth state: \(viewModel.bluetoothState.rawValue)",
                    systemImage: "antenna.radiowaves.left.and.right.slash"
                )
                .font(.footnote)
                .foregroundStyle(.orange)
            }

            if let errorMessage = viewModel.lastErrorMessage, !errorMessage.isEmpty {
                Label(errorMessage, systemImage: "exclamationmark.triangle.fill")
                    .font(.footnote)
                    .foregroundStyle(.red)
            }
        } header: {
            Text("Status")
        } footer: {
            Text("Keep this app open in the foreground to maintain Bluetooth pairing and the encrypted Link session.")
        }
    }

    private var pairingSection: some View {
        Section("Pairing and Session") {
            if case .pairing(let advertisedName) = viewModel.status {
                VStack(alignment: .leading, spacing: 6) {
                    Text("Bluetooth pairing mode is active.")
                        .font(.subheadline.weight(.medium))
                    Text("On your second phone, open the Muse app, enable Allow community devices, and select \(advertisedName).")
                        .font(.footnote)
                        .foregroundStyle(.secondary)
                }
                .padding(.vertical, 4)

                Button("Cancel Pairing", role: .cancel) {
                    isTokenFieldFocused = false
                    viewModel.cancelPairing()
                }
            } else if !viewModel.isPaired {
                Button {
                    isTokenFieldFocused = false
                    viewModel.startPairing()
                } label: {
                    Label("Pair with Muse", systemImage: "dot.radiowaves.left.and.right")
                }
                .disabled(!viewModel.canStartPairing)

                if !viewModel.hasSDKToken {
                    Text("Step 1: Save an SDK token below. Step 2: Tap Pair with Muse here before you add this iPhone in the Muse app.")
                        .font(.footnote)
                        .foregroundStyle(.secondary)
                } else {
                    Text("Tap Pair with Muse first to enter Bluetooth pairing mode on this iPhone. Then add \(viewModel.bleName) in the Muse app on your second phone.")
                        .font(.footnote)
                        .foregroundStyle(.secondary)
                }
            } else {
                if viewModel.isSessionActive {
                    Button {
                        isTokenFieldFocused = false
                        viewModel.disconnect()
                    } label: {
                        Label("Disconnect Session", systemImage: "bolt.slash")
                    }
                } else {
                    Button {
                        isTokenFieldFocused = false
                        viewModel.connect()
                    } label: {
                        Label("Connect to Muse", systemImage: "bolt.fill")
                    }
                    .disabled(viewModel.status.isBusy)
                }

                Button {
                    isTokenFieldFocused = false
                    viewModel.pairAgain()
                } label: {
                    Label("Pair Again", systemImage: "arrow.triangle.2.circlepath")
                }
                .disabled(!viewModel.canStartPairing)

                Button(role: .destructive) {
                    isTokenFieldFocused = false
                    showUnpairConfirmation = true
                } label: {
                    Label("Unpair", systemImage: "trash")
                }
                .disabled(viewModel.status.isBusy)
            }
        }
    }

    private var sdkTokenSection: some View {
        Section {
            if !viewModel.hasSDKToken {
                tokenInputField(placeholder: "Paste SDK token (mgst_...)")

                if let validationError = viewModel.tokenValidationError {
                    Text(validationError)
                        .font(.footnote)
                        .foregroundStyle(.red)
                }

                Button("Save Token") {
                    submitToken()
                }
                .disabled(!hasTrimmedTokenInput)
            } else if !viewModel.isEditingSDKToken {
                HStack(spacing: 12) {
                    VStack(alignment: .leading, spacing: 2) {
                        Text("SDK Token")
                            .font(.subheadline)
                        Text(viewModel.compactSDKTokenFingerprint)
                            .font(.caption.monospaced())
                            .foregroundStyle(.secondary)
                            .lineLimit(1)
                            .fixedSize(horizontal: true, vertical: false)
                    }

                    Spacer(minLength: 8)

                    Button("Edit") {
                        viewModel.beginEditingSDKToken()
                        isTokenFieldFocused = true
                    }
                    .buttonStyle(.borderless)
                    .font(.subheadline)

                    Button("Remove", role: .destructive) {
                        isTokenFieldFocused = false
                        viewModel.clearSDKToken()
                    }
                    .buttonStyle(.borderless)
                    .font(.subheadline)
                }
                .padding(.vertical, 2)
            } else {
                Text("Current: \(viewModel.compactSDKTokenFingerprint)")
                    .font(.caption.monospaced())
                    .foregroundStyle(.secondary)
                    .lineLimit(1)

                tokenInputField(placeholder: "Paste new SDK token (mgst_...)")

                if let validationError = viewModel.tokenValidationError {
                    Text(validationError)
                        .font(.footnote)
                        .foregroundStyle(.red)
                }

                HStack(spacing: 16) {
                    Button("Save Token") {
                        submitToken()
                    }
                    .buttonStyle(.borderless)
                    .fontWeight(.semibold)
                    .disabled(!hasTrimmedTokenInput)

                    Spacer(minLength: 8)

                    Button("Cancel", role: .cancel) {
                        isTokenFieldFocused = false
                        viewModel.cancelEditingSDKToken()
                    }
                    .buttonStyle(.borderless)
                }
            }
        } header: {
            Text("SDK Token")
        } footer: {
            Text("Stored in the iOS Keychain. Only a redacted SHA-256 fingerprint appears here.")
        }
    }

    private func tokenInputField(placeholder: String) -> some View {
        SecureField(placeholder, text: $viewModel.sdkTokenInput)
            .textInputAutocapitalization(.never)
            .autocorrectionDisabled(true)
            .focused($isTokenFieldFocused)
            .submitLabel(.done)
            .onSubmit {
                if hasTrimmedTokenInput {
                    submitToken()
                }
            }
    }

    private func submitToken() {
        viewModel.saveSDKToken()
        if viewModel.tokenValidationError == nil {
            isTokenFieldFocused = false
        }
    }

    private var commandsSection: some View {
        Section("Registered Commands") {
            ForEach(viewModel.registeredCommands, id: \.name) { spec in
                VStack(alignment: .leading, spacing: 2) {
                    Text(spec.name)
                        .font(.subheadline.monospaced())
                    Text(spec.description)
                        .font(.caption)
                        .foregroundStyle(.secondary)
                }
                .padding(.vertical, 2)
            }
        }
    }

    private var activityLogSection: some View {
        Section {
            if viewModel.logs.isEmpty {
                Text("No activity recorded yet.")
                    .font(.footnote)
                    .foregroundStyle(.secondary)
            } else {
                ForEach(viewModel.logs) { entry in
                    VStack(alignment: .leading, spacing: 2) {
                        HStack(spacing: 6) {
                            Text(Self.timeFormatter.string(from: entry.timestamp))
                                .foregroundStyle(.secondary)
                            Text(entry.level.label)
                                .fontWeight(.semibold)
                                .foregroundStyle(color(for: entry.level))
                            Text(entry.category)
                                .foregroundStyle(.secondary)
                        }
                        .font(.caption2.monospaced())

                        Text(entry.message)
                            .font(.caption)
                    }
                    .padding(.vertical, 2)
                }
            }
        } header: {
            HStack {
                Text("Activity Log")
                Spacer()
                if !viewModel.logs.isEmpty {
                    Button("Clear") {
                        viewModel.clearLogs()
                    }
                    .font(.caption)
                    .textCase(nil)
                }
            }
        }
    }

    // MARK: - Styling Helpers

    private var statusIconName: String {
        switch viewModel.status {
        case .unpaired:
            return "iphone.slash"
        case .pairing:
            return "dot.radiowaves.left.and.right"
        case .connecting, .reconnecting:
            return "network"
        case .connected:
            return "checkmark.circle.fill"
        case .disconnected:
            return "pause.circle"
        case .unpairing:
            return "trash.circle"
        case .error:
            return "exclamationmark.triangle.fill"
        }
    }

    private var statusColor: Color {
        switch viewModel.status {
        case .unpaired, .disconnected:
            return .secondary
        case .pairing, .connecting, .reconnecting, .unpairing:
            return .blue
        case .connected:
            return .green
        case .error:
            return .red
        }
    }

    private func color(for level: GadgetLogLevel) -> Color {
        switch level {
        case .debug:
            return .secondary
        case .info:
            return .blue
        case .warning:
            return .orange
        case .error:
            return .red
        }
    }
}

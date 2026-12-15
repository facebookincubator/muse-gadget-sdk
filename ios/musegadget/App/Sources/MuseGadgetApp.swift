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

import SwiftUI
import UIKit

/// Entry point for the Muse Gadget iOS app.
@main
struct MuseGadgetApp: App {
    @StateObject private var viewModel: GadgetViewModel
    @Environment(\.scenePhase) private var scenePhase

    private let isTestHost: Bool

    init() {
        let runningTests = ProcessInfo.processInfo.environment["XCTestConfigurationFilePath"] != nil
        self.isTestHost = runningTests
        if runningTests {
            _viewModel = StateObject(wrappedValue: GadgetViewModel.makeTestHost())
        } else {
            _viewModel = StateObject(wrappedValue: GadgetViewModel.makeLive())
        }
    }

    var body: some Scene {
        WindowGroup {
            ContentView(viewModel: viewModel)
                .task {
                    guard !isTestHost else { return }
                    viewModel.loadInitialState()
                }
                .onAppear {
                    guard !isTestHost else { return }
                    updateIdleTimer(for: scenePhase)
                }
                .onChange(of: scenePhase) { _, newPhase in
                    guard !isTestHost else { return }
                    updateIdleTimer(for: newPhase)
                    viewModel.handleScenePhaseChange(newPhase)
                }
        }
    }

    /// Keeps the screen awake while the app stays active in the foreground.
    private func updateIdleTimer(for phase: ScenePhase) {
        UIApplication.shared.isIdleTimerDisabled = (phase == .active)
    }
}

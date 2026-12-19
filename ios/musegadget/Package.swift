// swift-tools-version: 5.9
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

import PackageDescription

let package = Package(
    name: "MuseGadgetKit",
    platforms: [
        .iOS(.v15),
        .macOS(.v13),
    ],
    products: [
        .library(
            name: "MuseGadgetKit",
            targets: ["MuseGadgetKit"]
        ),
    ],
    targets: [
        .target(
            name: "MuseGadgetKit",
            resources: [
                .process("Resources"),
            ]
        ),
        .testTarget(
            name: "MuseGadgetKitTests",
            dependencies: ["MuseGadgetKit"]
        ),
    ]
)

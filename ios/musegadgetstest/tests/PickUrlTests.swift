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

/* A pick URL (musegadgetstest://pick/<what>) acts only with the bench marker, as Android's --es pick:
 * any app or web page can open a URL. */
enum PickUrlTests {
    static func check(_ ok: Bool, _ what: String, line: Int = #line) {
        Tests.check(ok, "PickUrlTests: " + what, line: line)
    }

    static func run() {
        let camera = URL(string: "musegadgetstest://pick/camera")!
        check(Extras.pick(from: camera, marker: false) == nil, "a pick acted without the bench marker")
        for what in ["stop", "pattern", "clip:bunny", "codec", "disconnect", "tone"] {
            check(Extras.pick(from: URL(string: "musegadgetstest://pick/" + what)!, marker: false) == nil,
                  "pick/\(what) acted without the bench marker")
        }
        check(Extras.pick(from: URL(string: "musegadgetscamera://pick/camera")!, marker: false) == nil,
              "the old scheme acted without the bench marker")

        check(Extras.pick(from: camera, marker: true) == "camera", "a bench phone's pick/camera ignored")
        check(Extras.pick(from: URL(string: "musegadgetstest://pick/clip:bunny")!, marker: true) == "clip:bunny",
              "a bench phone's pick/clip:bunny ignored")
        check(Extras.pick(from: URL(string: "musegadgetscamera://pick/stop")!, marker: true) == "stop",
              "the old scheme ignored on a bench phone")
        check(Extras.pick(from: URL(string: "musegadgetstest://other/camera")!, marker: true) == nil,
              "a URL that isn't a pick picked")
        check(Extras.pick(from: URL(string: "musegadgetstest://pick")!, marker: true) == nil, "an empty pick picked")

        /* This executable is no development build: the default, the real marker, is off. */
        check(Extras.pick(from: camera) == nil, "a pick acted outside a development build")
    }
}

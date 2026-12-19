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
import XCTest
@testable import MuseGadgetKit

final class DeviceGuideTests: XCTestCase {
    func testBundledGuidePassesAllSixPolicyChecksAndContainsZeroLegacyBranding() throws {
        let guide = try DeviceGuide.loadBundledGuide()
        XCTAssertEqual(DeviceGuide.policyProblems(in: guide), [])
        XCTAssertTrue(guide.hasPrefix("# "))
        XCTAssertLessThanOrEqual(guide.utf8.count, DeviceGuide.maxRepositoryBytes)
        XCTAssertFalse(guide.contains("<!--"))

        // Verify zero occurrences of legacy product name anywhere in the guide (case-insensitive).
        let forbidden = ["H", "a", "t", "c", "h"].joined().lowercased()
        XCTAssertFalse(guide.lowercased().contains(forbidden))

        let payload = DeviceGuide.payload(for: guide)
        XCTAssertEqual(payload["format"]?.stringValue, "markdown")
        XCTAssertEqual(payload["guide"]?.stringValue, guide)
    }

    func testLeadingCommentStrippingAndUnclosedCommentRejection() throws {
        let raw = "<!--\nCopyright header\n-->\r\n\n# Device\n\nBody.\n"
        XCTAssertEqual(try DeviceGuide.stripLeadingComment(raw), "# Device\n\nBody.\n")

        XCTAssertThrowsError(try DeviceGuide.stripLeadingComment("<!-- unclosed\n# Device\n")) { error in
            XCTAssertEqual(error as? DeviceGuideError, .unclosedLicenseComment)
        }
    }

    func testAllSixMechanicalPolicyRulesRejectViolations() {
        // 1. Links
        XCTAssertTrue(DeviceGuide.policyProblems(in: "# Device\n\nSee https://example.com\n").contains(.containsLink))
        XCTAssertTrue(DeviceGuide.policyProblems(in: "# Device\n\nSee www.example.com\n").contains(.containsLink))

        // 2. HTML
        XCTAssertTrue(DeviceGuide.policyProblems(in: "# Device\n\n<b>Bold</b>\n").contains(.containsHTML))
        XCTAssertTrue(DeviceGuide.policyProblems(in: "# Device\n\n<!-- comment -->\n").contains(.containsHTML))

        // 3. Code blocks
        XCTAssertTrue(DeviceGuide.policyProblems(in: "# Device\n\n```\ncode\n```\n").contains(.containsCodeBlock))
        XCTAssertTrue(DeviceGuide.policyProblems(in: "# Device\n\n~~~\ncode\n~~~\n").contains(.containsCodeBlock))

        // 4. Control characters (CR, tab, NUL, DEL)
        XCTAssertTrue(DeviceGuide.policyProblems(in: "# Device\r\n\nBody\n").contains(.containsControlCharacter))
        XCTAssertTrue(DeviceGuide.policyProblems(in: "# Device\n\n\tIndented\n").contains(.containsControlCharacter))
        XCTAssertTrue(DeviceGuide.policyProblems(in: "# Device\n\n\u{0000}\n").contains(.containsControlCharacter))

        // 5. Single H1 on line 1
        XCTAssertTrue(DeviceGuide.policyProblems(in: "No heading\n").contains(.invalidTopLevelHeading))
        XCTAssertTrue(DeviceGuide.policyProblems(in: "\n# Late heading\n").contains(.invalidTopLevelHeading))
        XCTAssertTrue(DeviceGuide.policyProblems(in: "# One\n\n# Two\n").contains(.invalidTopLevelHeading))

        // 6. Size limit (2048 B for repository guides)
        let oversize = "# Title\n\n" + String(repeating: "a", count: DeviceGuide.maxRepositoryBytes)
        XCTAssertTrue(DeviceGuide.policyProblems(in: oversize).contains(.exceedsSizeLimit))
        XCTAssertTrue(DeviceGuide.policyProblems(in: "").contains(.emptyGuide))
    }

    func testModelValidationMatchesDeviceContract() throws {
        XCTAssertNoThrow(try DeviceGuide.validateModel(
            modelID: "muse-gadget-ios",
            modelName: "iOS gadget",
            guide: "# iPhone gadget\n"
        ))
        XCTAssertThrowsError(try DeviceGuide.validateModel(modelID: "Bad_ID", modelName: "Valid")) { error in
            XCTAssertEqual(error as? DeviceGuideError, .invalidModelID)
        }
        XCTAssertThrowsError(try DeviceGuide.validateModel(modelID: "valid-id", modelName: "Bad\"Name")) { error in
            XCTAssertEqual(error as? DeviceGuideError, .invalidModelName)
        }
        XCTAssertThrowsError(try DeviceGuide.validateModel(modelID: "valid-id", modelName: "Bad\\Name")) { error in
            XCTAssertEqual(error as? DeviceGuideError, .invalidModelName)
        }
    }
}

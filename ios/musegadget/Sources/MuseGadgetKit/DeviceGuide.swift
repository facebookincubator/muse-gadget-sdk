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

/// Policy violations checked against `protocols/DEVICE.md`.
public enum DeviceGuideViolation: String, Equatable, Hashable, Sendable {
    case containsLink = "contains_link"
    case containsHTML = "contains_html"
    case containsCodeBlock = "contains_code_block"
    case containsControlCharacter = "contains_control_character"
    case invalidTopLevelHeading = "invalid_top_level_heading"
    case exceedsSizeLimit = "exceeds_size_limit"
    case emptyGuide = "empty_guide"
}

/// Errors returned while loading or validating the device usage guide.
public enum DeviceGuideError: Error, Equatable, Sendable {
    case resourceNotFound
    case unreadableResource
    case unclosedLicenseComment
    case invalidSize(bytes: Int, maxBytes: Int)
    case policyViolation([DeviceGuideViolation])
    case invalidModelID
    case invalidModelName
}

/// Loads and validates the Markdown guide returned by `device.guide`.
public enum DeviceGuide {
    public static let commandName = "device.guide"
    public static let maxCustomBytes = 4096
    public static let maxRepositoryBytes = 2048
    public static let maxModelNameBytes = 128

    public static let commandSpec = GadgetCommandSpec(
        name: commandName,
        description: "This device's usage guide (Markdown): what it is, its controls and limits.",
        required: [:],
        optional: [:]
    )

    /// Removes a leading HTML license comment (`<!-- ... -->`) and trailing line breaks.
    public static func stripLeadingComment(_ raw: String) throws -> String {
        guard raw.hasPrefix("<!--") else {
            return raw
        }
        guard let endRange = raw.range(of: "-->") else {
            throw DeviceGuideError.unclosedLicenseComment
        }
        let scalars = raw.unicodeScalars
        var cursor = endRange.upperBound
        while cursor < scalars.endIndex {
            let scalar = scalars[cursor]
            if scalar == "\n" || scalar == "\r" {
                cursor = scalars.index(after: cursor)
            } else {
                break
            }
        }
        return String(scalars[cursor...])
    }

    /// Checks all six mechanical rules from `protocols/DEVICE.md`.
    public static func policyProblems(
        in guide: String,
        maxBytes: Int = maxRepositoryBytes
    ) -> [DeviceGuideViolation] {
        var problems: [DeviceGuideViolation] = []
        let utf8Count = guide.utf8.count
        if utf8Count == 0 {
            problems.append(.emptyGuide)
        }
        if utf8Count > maxBytes {
            problems.append(.exceedsSizeLimit)
        }
        if matchesPattern(#"https?://|www\."#, in: guide) {
            problems.append(.containsLink)
        }
        if matchesPattern(#"<[A-Za-z!/]"#, in: guide) {
            problems.append(.containsHTML)
        }
        if matchesPattern(#"(?m)^[ \t]*(```|~~~)"#, in: guide) {
            problems.append(.containsCodeBlock)
        }
        if containsDisallowedControlCharacter(in: guide) {
            problems.append(.containsControlCharacter)
        }
        let h1Count = countLinesStartingWithH1(in: guide)
        if !guide.hasPrefix("# ") || h1Count != 1 {
            problems.append(.invalidTopLevelHeading)
        }
        return problems
    }

    /// Validates a custom guide against the runtime UTF-8 size budget (1 to 4096 bytes).
    public static func validateCustomGuide(_ guide: String) throws -> String {
        let size = guide.utf8.count
        guard size > 0 && size <= maxCustomBytes else {
            throw DeviceGuideError.invalidSize(bytes: size, maxBytes: maxCustomBytes)
        }
        return guide
    }

    /// Validates a repository guide against all six `protocols/DEVICE.md` mechanical rules.
    public static func validateRepositoryGuide(_ guide: String) throws -> String {
        let problems = policyProblems(in: guide, maxBytes: maxRepositoryBytes)
        guard problems.isEmpty else {
            throw DeviceGuideError.policyViolation(problems)
        }
        return guide
    }

    /// Loads `Resources/guide.md`, removes the license comment, and checks all policy rules.
    public static func loadBundledGuide() throws -> String {
        guard let url = Bundle.module.url(forResource: "guide", withExtension: "md") else {
            throw DeviceGuideError.resourceNotFound
        }
        guard let raw = try? String(contentsOf: url, encoding: .utf8) else {
            throw DeviceGuideError.unreadableResource
        }
        let stripped = try stripLeadingComment(raw)
        return try validateRepositoryGuide(stripped)
    }

    /// Builds the `device.guide` command response payload.
    public static func payload(for guide: String) -> [String: JSONValue] {
        [
            "format": .string("markdown"),
            "guide": .string(guide),
        ]
    }

    /// Validates `model_id`, `model_name`, and optional `guide` against `protocols/DEVICE.md`.
    public static func validateModel(
        modelID: String,
        modelName: String,
        guide: String? = nil
    ) throws {
        guard isValidModelID(modelID) else {
            throw DeviceGuideError.invalidModelID
        }
        guard isValidModelName(modelName) else {
            throw DeviceGuideError.invalidModelName
        }
        if let guide {
            _ = try validateCustomGuide(guide)
        }
    }

    /// Checks `[a-z0-9-]{1,64}`.
    public static func isValidModelID(_ value: String) -> Bool {
        let bytes = Array(value.utf8)
        guard bytes.count >= 1 && bytes.count <= 64 else { return false }
        for b in bytes {
            let isLower = b >= 0x61 && b <= 0x7A
            let isDigit = b >= 0x30 && b <= 0x39
            let isHyphen = b == 0x2D
            if !(isLower || isDigit || isHyphen) {
                return false
            }
        }
        return true
    }

    /// Checks 1 to 128 printable ASCII characters without `"` or `\`.
    public static func isValidModelName(_ value: String) -> Bool {
        let bytes = Array(value.utf8)
        guard bytes.count >= 1 && bytes.count <= maxModelNameBytes else { return false }
        for b in bytes {
            if b < 0x20 || b > 0x7E || b == 0x22 || b == 0x5C {
                return false
            }
        }
        return true
    }

    private static func matchesPattern(_ pattern: String, in text: String) -> Bool {
        guard let regex = try? NSRegularExpression(pattern: pattern) else {
            return false
        }
        let range = NSRange(text.startIndex..., in: text)
        return regex.firstMatch(in: text, range: range) != nil
    }

    private static func containsDisallowedControlCharacter(in text: String) -> Bool {
        for scalar in text.unicodeScalars {
            let v = scalar.value
            if (v <= 0x09) || (v >= 0x0B && v <= 0x1F) || (v >= 0x7F && v <= 0x9F) {
                return true
            }
        }
        return false
    }

    private static func countLinesStartingWithH1(in text: String) -> Int {
        var count = 0
        for line in text.split(separator: "\n", omittingEmptySubsequences: false) {
            if line.hasPrefix("# ") {
                count += 1
            }
        }
        return count
    }
}

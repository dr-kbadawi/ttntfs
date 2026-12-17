// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2026 TechTag GmbH
//
// Localization helpers. The key is the English source string, which is also
// what the development language ships, so a missing translation shows English
// rather than a raw key. SwiftUI localizes plain string literals by itself;
// these helpers are for strings built in code: messages, formatted text and
// AppKit alerts.

import Foundation

/// The translation of `key` from the main bundle's Localizable.strings.
func L(_ key: String) -> String {
    NSLocalizedString(key, comment: "")
}

/// A format string and its arguments, translated as one unit. Keeping the
/// placeholders in the translated string lets a translation reorder them.
func L(_ key: String, _ args: CVarArg...) -> String {
    String(format: NSLocalizedString(key, comment: ""), arguments: args)
}

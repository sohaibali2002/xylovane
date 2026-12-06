// Design brief for the Xylovane app (v0.4.0)
//
// Who it is for: a quant sitting with a phone or a laptop who wants to know,
// in under a minute, whether an idea survives costs and out-of-sample testing.
//
// The one job per screen:
//   Dataset  - get data on device (generate or open) with no ceremony.
//   Build    - stack conditions from a fixed palette and feel the parameters.
//   Results  - one curve, one drawdown band, four numbers that decide.
//   Sweep    - see the whole parameter surface and how fragile its best cell is.
//
// Mood: exact, quiet, instrument-panel. Not a trading app selling signals.
//
// Direction: technical editorial - near-black surface, one amber accent for
// "this is the number that matters", tabular figures, hairline rules, no cards
// with shadows, no gradients behind data. Numbers are large and set in a
// monospaced face; prose is small and set in the system text face.
//
// The one memorable thing: the equity curve is drawn at 120 Hz from the
// engine's own memory as a min/max band, so panning across millions of bars
// never shows a different shape than the data has.

import SwiftUI

/// Design tokens. One accent, one set of neutrals, two radii, two text sizes,
/// and nothing else: every colour and measurement in the app comes from here.
enum Theme {
    // Neutrals, dark-first because the chart is the subject.
    static let background = Color(red: 0.055, green: 0.063, blue: 0.075)
    static let surface = Color(red: 0.086, green: 0.098, blue: 0.114)
    static let surfaceRaised = Color(red: 0.118, green: 0.133, blue: 0.153)
    static let border = Color(red: 0.196, green: 0.216, blue: 0.243)
    static let text = Color(red: 0.925, green: 0.933, blue: 0.941)
    static let muted = Color(red: 0.588, green: 0.616, blue: 0.655)

    // One accent, used for the live number and the current selection only.
    static let accent = Color(red: 0.945, green: 0.706, blue: 0.259)
    static let positive = Color(red: 0.361, green: 0.749, blue: 0.541)
    static let negative = Color(red: 0.878, green: 0.408, blue: 0.396)

    // Two radii.
    static let radius: CGFloat = 10
    static let radiusSmall: CGFloat = 6

    // Two elevations, both hairline: this is an instrument, not a card deck.
    static let hairline: CGFloat = 0.5
    static let divider = Color.white.opacity(0.06)

    // Type: six steps, display to caption. Tabular numerals everywhere a value
    // can change, so digits do not jump while a sweep runs.
    static let display = Font.system(size: 34, weight: .semibold, design: .monospaced)
    static let title = Font.system(size: 22, weight: .semibold)
    static let heading = Font.system(size: 16, weight: .semibold)
    static let body = Font.system(size: 14, weight: .regular)
    static let mono = Font.system(size: 15, weight: .medium, design: .monospaced)
    static let caption = Font.system(size: 12, weight: .regular)

    // Spacing scale, 4 pt base.
    static let s1: CGFloat = 4
    static let s2: CGFloat = 8
    static let s3: CGFloat = 12
    static let s4: CGFloat = 16
    static let s6: CGFloat = 24
    static let s8: CGFloat = 32

    /// Colour for a value whose sign matters.
    static func sign(_ value: Double) -> Color {
        value > 0 ? positive : (value < 0 ? negative : muted)
    }
}

/// A labelled statistic. One number, its name, and a short note on what it
/// means - the dashboard has four of these and nothing decorative.
struct StatBadge: View {
    let label: String
    let value: String
    let note: String
    var tint: Color = Theme.text
    var isEmphasised: Bool = false

    var body: some View {
        VStack(alignment: .leading, spacing: Theme.s1) {
            Text(label.uppercased())
                .font(Theme.caption)
                .tracking(0.6)
                .foregroundStyle(Theme.muted)
            Text(value)
                .font(isEmphasised ? Theme.display : Theme.mono)
                .foregroundStyle(tint)
                .monospacedDigit()
                .lineLimit(1)
                .minimumScaleFactor(0.6)
            Text(note)
                .font(Theme.caption)
                .foregroundStyle(Theme.muted.opacity(0.8))
                .lineLimit(2)
                .fixedSize(horizontal: false, vertical: true)
        }
        .frame(maxWidth: .infinity, alignment: .leading)
        .padding(Theme.s3)
        .background(Theme.surface)
        .clipShape(RoundedRectangle(cornerRadius: Theme.radiusSmall))
        .overlay(
            RoundedRectangle(cornerRadius: Theme.radiusSmall)
                .stroke(Theme.border, lineWidth: Theme.hairline))
        .accessibilityElement(children: .combine)
    }
}

/// A primary action. 44 pt minimum height on touch platforms.
struct PrimaryButtonStyle: ButtonStyle {
    var tint: Color = Theme.accent

    func makeBody(configuration: Configuration) -> some View {
        configuration.label
            .font(Theme.heading)
            .foregroundStyle(Color.black.opacity(0.9))
            .padding(.horizontal, Theme.s4)
            .frame(minHeight: 44)
            .background(tint.opacity(configuration.isPressed ? 0.75 : 1))
            .clipShape(RoundedRectangle(cornerRadius: Theme.radiusSmall))
    }
}

/// A quiet action: same hit area, no fill.
struct QuietButtonStyle: ButtonStyle {
    func makeBody(configuration: Configuration) -> some View {
        configuration.label
            .font(Theme.body)
            .foregroundStyle(Theme.text)
            .padding(.horizontal, Theme.s3)
            .frame(minHeight: 44)
            .background(Theme.surfaceRaised.opacity(configuration.isPressed ? 1 : 0.6))
            .clipShape(RoundedRectangle(cornerRadius: Theme.radiusSmall))
            .overlay(
                RoundedRectangle(cornerRadius: Theme.radiusSmall)
                    .stroke(Theme.border, lineWidth: Theme.hairline))
    }
}

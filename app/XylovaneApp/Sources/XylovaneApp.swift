// The app entry point. Same four screens on macOS and iOS: a sidebar-style
// list of sections on the left on a wide window, a tab bar on a phone.

import SwiftUI
import XylovaneKit

enum AppSection: String, CaseIterable, Identifiable {
    case data = "Data"
    case build = "Build"
    case results = "Results"
    case sweep = "Sweep"

    var id: String { rawValue }

    var systemImage: String {
        switch self {
        case .data: return "externaldrive"
        case .build: return "slider.horizontal.3"
        case .results: return "chart.xyaxis.line"
        case .sweep: return "square.grid.3x3"
        }
    }
}

@main
struct XylovaneApp: App {
    @State private var model = AppModel()

    var body: some Scene {
        WindowGroup {
            RootView()
                .environment(model)
                .preferredColorScheme(.dark)
        }
        #if os(macOS)
        .defaultSize(width: 1_080, height: 760)
        .windowToolbarStyle(.unifiedCompact)
        #endif
    }
}

struct RootView: View {
    @Environment(AppModel.self) private var model
    @State private var selection: AppSection = .data

    var body: some View {
        TabView(selection: $selection) {
            ForEach(AppSection.allCases) { section in
                screen(for: section)
                    .tabItem { Label(section.rawValue, systemImage: section.systemImage) }
                    .tag(section)
            }
        }
        .tint(Theme.accent)
    }

    @ViewBuilder
    private func screen(for section: AppSection) -> some View {
        switch section {
        case .data: DatasetScreen()
        case .build: BuilderScreen()
        case .results: ResultsScreen()
        case .sweep: SweepScreen()
        }
    }
}

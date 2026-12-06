// The Metal chart: uploads an equity curve once, decimates it on the GPU for
// the current width and view window, and draws the resulting min/max band at
// the display's refresh rate (120 Hz on ProMotion).
//
// Honest limits, because a chart is easy to overstate:
//   * iOS Metal has no 64-bit floats, so the curve is converted to Float once
//     per dataset/run upload. The conversion is one pass over the array, not a
//     per-frame copy.
//   * The y axis fits the whole curve, so panning and zooming change x only.
//     Rescaling y per window would need a read-back of the GPU's own min/max.
//   * Downsampling runs in a compute kernel rather than a vertex shader: a
//     vertex shader cannot reduce a varying number of samples per column, so
//     per-pixel min/max needs its own pass.

import Metal
import MetalKit
import SwiftUI
#if canImport(Accelerate)
import Accelerate
#endif

/// The visible slice of the curve, as fractions of the whole.
struct ChartWindow: Equatable {
    var start: Double = 0
    var end: Double = 1

    var clamped: ChartWindow {
        let low = min(max(0, start), 0.95)
        let high = min(max(low + 0.05, end), 1)
        return ChartWindow(start: low, end: high)
    }

    mutating func pan(by fraction: Double) {
        let width = end - start
        let target = min(max(0, start + fraction), 1 - width)
        start = target
        end = target + width
    }

    mutating func zoom(by factor: Double, anchor: Double = 0.5) {
        let width = end - start
        let newWidth = min(1, max(0.01, width / factor))
        let pivot = start + width * anchor
        var newStart = pivot - newWidth * anchor
        newStart = min(max(0, newStart), 1 - newWidth)
        start = newStart
        end = newStart + newWidth
    }
}

final class EquityChartRenderer: NSObject, MTKViewDelegate {
    private let device: MTLDevice
    private let queue: MTLCommandQueue
    private let decimatePipeline: MTLComputePipelineState
    private let bandPipeline: MTLRenderPipelineState

    private var samples: MTLBuffer?
    private var band: MTLBuffer?
    private var sampleCount = 0
    private var yMin: Float = 0
    private var yMax: Float = 1
    private var tint = SIMD4<Float>(0.945, 0.706, 0.259, 0.28)

    /// Visible slice, driven by the SwiftUI gestures.
    var window = ChartWindow()

    init?(device: MTLDevice) {
        guard let queue = device.makeCommandQueue() else { return nil }
        let library: MTLLibrary
        do {
            library = try device.makeLibrary(source: xylovaneShaderSource, options: nil)
        } catch {
            assertionFailure("shader compilation failed: \(error)")
            return nil
        }
        guard let decimate = library.makeFunction(name: "decimate"),
              let vertex = library.makeFunction(name: "bandVertex"),
              let fragment = library.makeFunction(name: "bandFragment") else {
            return nil
        }
        do {
            decimatePipeline = try device.makeComputePipelineState(function: decimate)
        } catch {
            assertionFailure("decimate pipeline failed: \(error)")
            return nil
        }
        let descriptor = MTLRenderPipelineDescriptor()
        descriptor.vertexFunction = vertex
        descriptor.fragmentFunction = fragment
        descriptor.colorAttachments[0].pixelFormat = .bgra8Unorm
        descriptor.colorAttachments[0].isBlendingEnabled = true
        descriptor.colorAttachments[0].rgbBlendOperation = .add
        descriptor.colorAttachments[0].sourceRGBBlendFactor = .sourceAlpha
        descriptor.colorAttachments[0].destinationRGBBlendFactor = .oneMinusSourceAlpha
        do {
            bandPipeline = try device.makeRenderPipelineState(descriptor: descriptor)
        } catch {
            assertionFailure("band pipeline failed: \(error)")
            return nil
        }
        self.device = device
        super.init()
        self.queue = queue
        // A generous upper bound: 6K-wide displays still fit two vertices per
        // column inside this capacity.
        band = device.makeBuffer(length: 8_192 * MemoryLayout<SIMD2<Float>>.stride,
                                 options: .storageModeShared)
    }

    /// The buffer the current upload came from. SwiftUI calls update on every
    /// state change, and re-converting two million doubles each time would cost
    /// more than drawing the frame, so an unchanged curve is a no-op here.
    private var uploadedBase: UnsafePointer<Double>?
    private var uploadedCount = 0

    /// Upload a curve. Called when a run finishes, not per frame.
    func upload(values: UnsafeBufferPointer<Double>) {
        if values.baseAddress == uploadedBase && values.count == uploadedCount {
            return
        }
        uploadedBase = values.baseAddress
        uploadedCount = values.count
        guard let device = samples?.device ?? MTLCreateSystemDefaultDevice(),
              values.count > 1 else {
            sampleCount = 0
            return
        }
        let count = values.count
        var floats = [Float](repeating: 0, count: count)
        floats.withUnsafeMutableBufferPointer { out in
            guard let base = out.baseAddress else { return }
            #if canImport(Accelerate)
            if let source = values.baseAddress {
                vDSP_vdpsp(source, 1, base, 1, vDSP_Length(count))
            }
            #else
            for index in 0..<count { base[index] = Float(values[index]) }
            #endif
        }
        if samples == nil || samples!.length < count * MemoryLayout<Float>.stride {
            samples = device.makeBuffer(length: count * MemoryLayout<Float>.stride,
                                        options: .storageModeShared)
        }
        guard let buffer = samples else { return }
        floats.withUnsafeBytes { raw in
            if let source = raw.baseAddress {
                buffer.contents().copyMemory(from: source, byteCount: raw.count)
            }
        }
        sampleCount = count
        var low = Float.greatestFiniteMagnitude
        var high = -Float.greatestFiniteMagnitude
        for value in floats where value.isFinite {
            low = min(low, value)
            high = max(high, value)
        }
        if !(low.isFinite && high.isFinite) || high <= low {
            low = 0
            high = 1
        }
        let padding = (high - low) * 0.04
        yMin = low - padding
        yMax = high + padding
    }

    func mtkView(_ view: MTKView, drawableSizeWillChange size: CGSize) {
        // Column count is derived per frame from the drawable width, so there
        // is nothing to recompute here.
    }

    func draw(in view: MTKView) {
        guard let drawable = view.currentDrawable,
              let descriptor = view.currentRenderPassDescriptor,
              let commandBuffer = queue.makeCommandBuffer() else { return }

        let width = max(1, Int(view.drawableSize.width.rounded()))
        let columns = min(width, 8_192)

        if let samples, let band, sampleCount > 1,
           let encoder = commandBuffer.makeComputeCommandEncoder() {
            encoder.setComputePipelineState(decimatePipeline)
            encoder.setBuffer(samples, offset: 0, index: 0)
            encoder.setBuffer(band, offset: 0, index: 1)
            var count = UInt32(sampleCount)
            var columnCount = UInt32(columns)
            var windowVector = SIMD2<Float>(Float(window.start), Float(window.end))
            encoder.setBytes(&count, length: MemoryLayout<UInt32>.stride, index: 2)
            encoder.setBytes(&columnCount, length: MemoryLayout<UInt32>.stride, index: 3)
            encoder.setBytes(&windowVector, length: MemoryLayout<SIMD2<Float>>.stride, index: 4)
            let group = MTLSize(width: 64, height: 1, depth: 1)
            let grid = MTLSize(width: columns, height: 1, depth: 1)
            encoder.dispatchThreads(grid, threadsPerThreadgroup: group)
            encoder.endEncoding()

            if let render = commandBuffer.makeRenderCommandEncoder(descriptor: descriptor) {
                render.setRenderPipelineState(bandPipeline)
                render.setVertexBuffer(band, offset: 0, index: 0)
                var columnCount32 = UInt32(columns)
                var range = SIMD2<Float>(yMin, yMax)
                var colour = tint
                render.setVertexBytes(&columnCount32, length: MemoryLayout<UInt32>.stride, index: 1)
                render.setVertexBytes(&range, length: MemoryLayout<SIMD2<Float>>.stride, index: 2)
                render.setVertexBytes(&colour, length: MemoryLayout<SIMD4<Float>>.stride, index: 3)
                render.drawPrimitives(type: .triangleStrip, vertexStart: 0,
                                     vertexCount: columns * 2)
                render.endEncoding()
            }
        }

        commandBuffer.present(drawable)
        commandBuffer.commit()
    }
}

// MARK: - SwiftUI wrapper

#if os(macOS)
private struct MetalViewRepresentable: NSViewRepresentable {
    let values: UnsafeBufferPointer<Double>
    let window: ChartWindow

    func makeCoordinator() -> EquityChartRenderer? {
        guard let device = MTLCreateSystemDefaultDevice() else { return nil }
        return EquityChartRenderer(device: device)
    }

    func makeNSView(context: Context) -> MTKView {
        let view = MTKView(frame: .zero, device: MTLCreateSystemDefaultDevice())
        view.delegate = context.coordinator
        view.preferredFramesPerSecond = 120
        view.enableSetNeedsDisplay = false
        view.isPaused = false
        view.framebufferOnly = true
        view.clearColor = MTLClearColor(red: 0.055, green: 0.063, blue: 0.075, alpha: 1)
        return view
    }

    func updateNSView(_ view: MTKView, context: Context) {
        context.coordinator?.window = window
        context.coordinator?.upload(values: values)
    }
}
#else
private struct MetalViewRepresentable: UIViewRepresentable {
    let values: UnsafeBufferPointer<Double>
    let window: ChartWindow

    func makeCoordinator() -> EquityChartRenderer? {
        guard let device = MTLCreateSystemDefaultDevice() else { return nil }
        return EquityChartRenderer(device: device)
    }

    func makeUIView(context: Context) -> MTKView {
        let view = MTKView(frame: .zero, device: MTLCreateSystemDefaultDevice())
        view.delegate = context.coordinator
        view.preferredFramesPerSecond = 120
        view.enableSetNeedsDisplay = false
        view.isPaused = false
        view.framebufferOnly = true
        view.clearColor = MTLClearColor(red: 0.055, green: 0.063, blue: 0.075, alpha: 1)
        return view
    }

    func updateUIView(_ view: MTKView, context: Context) {
        context.coordinator?.window = window
        context.coordinator?.upload(values: values)
    }
}
#endif

/// The chart as the results screen uses it: a Metal band with pan and pinch
/// gestures, and a plain empty state when there is no curve yet.
struct EquityChart: View {
    let values: UnsafeBufferPointer<Double>
    @State private var window = ChartWindow()
    @State private var dragAnchor: ChartWindow?

    var body: some View {
        ZStack {
            MetalViewRepresentable(values: values, window: window)
                .clipShape(RoundedRectangle(cornerRadius: Theme.radius))
            if values.count < 2 {
                Text("Run a strategy to draw its equity curve.")
                    .font(Theme.body)
                    .foregroundStyle(Theme.muted)
            }
        }
        .overlay(alignment: .topTrailing) {
            Text("\(Int((window.end - window.start) * 100))% window")
                .font(Theme.caption)
                .foregroundStyle(Theme.muted)
                .padding(Theme.s2)
        }
        .gesture(
            DragGesture()
                .onChanged { gesture in
                    let anchor = dragAnchor ?? window
                    if dragAnchor == nil { dragAnchor = anchor }
                    var updated = anchor
                    updated.pan(by: -Double(gesture.translation.width) / 1_200)
                    window = updated.clamped
                }
                .onEnded { _ in dragAnchor = nil }
        )
        .gesture(
            MagnificationGesture()
                .onChanged { scale in
                    var updated = window
                    updated.zoom(by: Double(scale))
                    window = updated.clamped
                }
        )
        .accessibilityLabel("Equity curve")
        .accessibilityValue(values.isEmpty ? "empty" : "\(values.count) samples")
    }
}

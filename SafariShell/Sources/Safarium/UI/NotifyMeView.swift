import AppKit
import SwiftUI

// MARK: - Manual Frequency Unit Model

enum FrequencyUnit: String, CaseIterable, Identifiable, Codable {
    case minutes = "Minutes"
    case hours = "Hours"
    case days = "Days"
    case weeks = "Weeks"
    case months = "Months"

    var id: String { rawValue }

    var singularLabel: String {
        switch self {
        case .minutes: return "Minute"
        case .hours: return "Hour"
        case .days: return "Day"
        case .weeks: return "Week"
        case .months: return "Month"
        }
    }

    var supportsSpecificTime: Bool {
        switch self {
        case .minutes, .hours:
            return false
        case .days, .weeks, .months:
            return true
        }
    }
}

// MARK: - Custom Safari Notify Me Bell Vector

struct SafariNotifyBellShape: Shape {
    func path(in rect: CGRect) -> Path {
        let w = rect.width
        let h = rect.height
        var path = Path()

        // Top handle loop
        let loopRadius = w * 0.115
        let loopCenter = CGPoint(x: w * 0.5, y: h * 0.155)
        path.addArc(
            center: loopCenter,
            radius: loopRadius,
            startAngle: .degrees(185),
            endAngle: .degrees(-5),
            clockwise: false
        )

        // Bell body dome & flared lip
        let bodyTopY = h * 0.21
        let lipY = h * 0.74
        let leftLipX = w * 0.145
        let rightLipX = w * 0.855
        let neckHalfW = w * 0.275

        path.move(to: CGPoint(x: w * 0.5 - neckHalfW, y: bodyTopY + h * 0.16))
        path.addCurve(
            to: CGPoint(x: w * 0.5 + neckHalfW, y: bodyTopY + h * 0.16),
            control1: CGPoint(x: w * 0.5 - neckHalfW, y: bodyTopY - h * 0.02),
            control2: CGPoint(x: w * 0.5 + neckHalfW, y: bodyTopY - h * 0.02)
        )
        // Right side flare down to lip
        path.addCurve(
            to: CGPoint(x: rightLipX, y: lipY - h * 0.045),
            control1: CGPoint(x: w * 0.5 + neckHalfW, y: h * 0.54),
            control2: CGPoint(x: rightLipX - w * 0.02, y: h * 0.63)
        )
        // Right lip corner
        path.addQuadCurve(
            to: CGPoint(x: rightLipX - w * 0.055, y: lipY + h * 0.02),
            control: CGPoint(x: rightLipX + w * 0.015, y: lipY + h * 0.02)
        )
        // Bottom lip line
        path.addLine(to: CGPoint(x: leftLipX + w * 0.055, y: lipY + h * 0.02))
        // Left lip corner
        path.addQuadCurve(
            to: CGPoint(x: leftLipX, y: lipY - h * 0.045),
            control: CGPoint(x: leftLipX - w * 0.015, y: lipY + h * 0.02)
        )
        // Left side curve back up to crown
        path.addCurve(
            to: CGPoint(x: w * 0.5 - neckHalfW, y: bodyTopY + h * 0.16),
            control1: CGPoint(x: leftLipX + w * 0.02, y: h * 0.63),
            control2: CGPoint(x: w * 0.5 - neckHalfW, y: h * 0.54)
        )
        path.closeSubpath()

        // Bottom clapper arc
        let clapperRadius = w * 0.135
        let clapperCenter = CGPoint(x: w * 0.5, y: lipY + h * 0.025)
        path.addArc(
            center: clapperCenter,
            radius: clapperRadius,
            startAngle: .degrees(12),
            endAngle: .degrees(168),
            clockwise: false
        )

        return path
    }
}

struct NotifyMeBellBadge: View {
    var size: CGFloat = 64
    private var scale: CGFloat { size / 64 }

    var body: some View {
        let bellGradient = LinearGradient(
            stops: [
                .init(color: Color(red: 0.14, green: 0.16, blue: 0.21), location: 0.00),
                .init(color: Color(red: 0.26, green: 0.43, blue: 0.65), location: 0.36),
                .init(color: Color(red: 0.70, green: 0.42, blue: 0.44), location: 0.68),
                .init(color: Color(red: 0.55, green: 0.71, blue: 0.53), location: 1.00)
            ],
            startPoint: .topLeading,
            endPoint: .bottomTrailing
        )

        return ZStack {
            RoundedRectangle(cornerRadius: size * 0.25, style: .continuous)
                .fill(Color.black.opacity(0.02))

            RoundedRectangle(cornerRadius: size * 0.25, style: .continuous)
                .strokeBorder(Color.black.opacity(0.075), lineWidth: 0.85 * scale)

            SafariNotifyBellShape()
                .fill(bellGradient.opacity(0.11))
                .frame(width: 38 * scale, height: 38 * scale)

            SafariNotifyBellShape()
                .stroke(
                    bellGradient,
                    style: StrokeStyle(lineWidth: 2.25 * scale, lineCap: .round, lineJoin: .round)
                )
                .frame(width: 38 * scale, height: 38 * scale)
        }
        .frame(width: size, height: size)
    }
}

// MARK: - Main View

struct NotifyMeView: View {
    let onCancel: () -> Void
    let onDone: () -> Void
    private let deleteReminder: (() throws -> Void)?
    let onSave: (String, NotifyMeSchedule) async throws -> Void

    init(task: NotifyMeTask?, editingSchedule: Bool = false,
         onCancel: @escaping () -> Void, onDone: @escaping () -> Void,
         onDelete: @escaping (NotifyMeTask) throws -> Void,
         onSave: @escaping (String, NotifyMeSchedule) async throws -> Void) {
        _isEditingSchedule = State(initialValue: editingSchedule)
        self.onCancel = onCancel
        self.onDone = onDone
        self.deleteReminder = task.map { reminder in { try onDelete(reminder) } }
        self.onSave = onSave
        if let task {
            _promptText = State(initialValue: task.prompt)
            _frequencyIntervalText = State(initialValue: String(task.schedule.interval))
            _frequencyUnit = State(initialValue: task.schedule.unit)
            _scheduledTime = State(initialValue: task.schedule.onceAt ?? task.schedule.time)
            _isOneOff = State(initialValue: task.schedule.isOneOff)
            _onceDate = State(initialValue: task.schedule.onceAt ?? Date())
        }
    }

    @State private var promptText: String = ""
    @State private var isEditingSchedule: Bool = false
    @State private var frequencyIntervalText: String = "1"
    @State private var frequencyUnit: FrequencyUnit = .days
    @State private var scheduledTime: Date = Date()
    /// "At": one check on `onceDate` at `scheduledTime`'s hour and minute. "Every": the repeating schedule.
    @State private var isOneOff: Bool = false
    @State private var onceDate: Date = Date()
    @State private var isAnalyzingPrompt: Bool = false
    @State private var analysisTask: Task<Void, Never>? = nil
    @State private var showSavedToast: Bool = false
    @State private var errorMessage: String?

    @FocusState private var isPromptFocused: Bool
    @FocusState private var isIntervalFocused: Bool
    @Namespace private var modeNamespace

    private var frequencyInterval: Int {
        let parsed = Int(frequencyIntervalText) ?? 1
        return min(max(parsed, 1), 999)
    }

    private var schedule: NotifyMeSchedule {
        let calendar = Calendar.current
        let time = calendar.dateComponents([.hour, .minute], from: scheduledTime)
        let hour = time.hour ?? 0, minute = time.minute ?? 0
        guard isOneOff else {
            return NotifyMeSchedule(interval: frequencyInterval, unit: frequencyUnit, hour: hour, minute: minute)
        }
        let moment = calendar.date(bySettingHour: hour, minute: minute, second: 0, of: onceDate) ?? onceDate
        return NotifyMeSchedule(interval: 1, unit: .days, hour: hour, minute: minute, onceAt: moment)
    }

    private var scheduleSummary: String { schedule.summary }

    private var canSubmit: Bool {
        analysisTask == nil && !promptText.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
    }

    var body: some View {
        notifyMeSheet
            .preferredColorScheme(.light)
        .onAppear {
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.12) {
                isPromptFocused = true
            }
        }
        .onDisappear { analysisTask?.cancel() }
        .onChange(of: promptText) {
            withAnimation(.easeOut(duration: 0.15)) { errorMessage = nil }
        }
        .onChange(of: frequencyIntervalText) { _, newValue in
            let digitsOnly = newValue.filter(\.isNumber)
            let clipped = String(digitsOnly.prefix(3))
            if clipped != newValue {
                frequencyIntervalText = clipped
            }
        }
        .onChange(of: isOneOff) { _, oneOff in
            // A one-off time that already passed starts at the next full hour instead.
            let calendar = Calendar.current
            if oneOff, let moment = schedule.onceAt, moment <= .now,
               let hour = calendar.dateInterval(of: .hour, for: .now)?.end {
                onceDate = hour
                scheduledTime = hour
            }
        }
        .onChange(of: isIntervalFocused) { _, focused in
            if !focused {
                frequencyIntervalText = "\(frequencyInterval)"
            }
        }
    }

    // MARK: - Modal Sheet Container

    private var notifyMeSheet: some View {
        VStack(alignment: .leading, spacing: 0) {
            VStack(alignment: .leading, spacing: 0) {
                NotifyMeBellBadge()
                    .padding(.top, 34)

                Text("Notify Me")
                    .font(.system(size: 24, weight: .bold))
                    .tracking(-0.35)
                    .foregroundStyle(Color(white: 0.13))
                    .padding(.top, 21)

                Text("Safari can let you know when a website updates the content you’re interested in.")
                    .font(.system(size: 15.5, weight: .medium))
                    .lineSpacing(2.2)
                    .foregroundStyle(Color(white: 0.43))
                    .fixedSize(horizontal: false, vertical: true)
                    .padding(.top, 7)

                Text("What should Safari look for?")
                    .font(.system(size: 15, weight: .semibold))
                    .foregroundStyle(Color(white: 0.40))
                    .padding(.top, 22)

                promptCapsuleField
                    .padding(.top, 14)

                if let errorMessage {
                    AISetupErrorLabel(message: errorMessage)
                        .padding(.top, 8)
                        .padding(.horizontal, 4)
                        .transition(.opacity.combined(with: .move(edge: .top)))
                }

                scheduleSection
                    .allowsHitTesting(analysisTask == nil)
                    .padding(.top, 18)
            }
            // 296 pt of text: the two-line description fits without orphaning its last word.
            .padding(.horizontal, 32)

            footerBar
                .padding(.top, 26)
                .padding(.trailing, 22)
                .padding(.bottom, 22)
        }
        .frame(width: 360)
        .fixedSize(horizontal: false, vertical: true)
        .background(
            RoundedRectangle(cornerRadius: 36, style: .continuous)
                .fill(Color(white: 0.925))
        )
        .overlay(
            RoundedRectangle(cornerRadius: 36, style: .continuous)
                .strokeBorder(Color.black.opacity(0.12), lineWidth: 0.75)
        )
        .shadow(color: Color.black.opacity(0.14), radius: 22, x: 0, y: 8)
        .animation(.spring(response: 0.28, dampingFraction: 0.86), value: isEditingSchedule)
        .animation(.spring(response: 0.28, dampingFraction: 0.86), value: frequencyUnit.supportsSpecificTime)
        .animation(.spring(response: 0.28, dampingFraction: 0.86), value: isOneOff)
    }

    // MARK: - Capsule Input Field

    private var promptCapsuleField: some View {
        ZStack {
            Capsule(style: .circular)
                .strokeBorder(
                    isPromptFocused
                        ? Color(red: 0.56, green: 0.75, blue: 0.98).opacity(0.65)
                        : Color.clear,
                    lineWidth: 2.75
                )

            ZStack(alignment: .leading) {
                Capsule(style: .circular)
                    .fill(Color.black.opacity(0.022))
                    .overlay(
                        Capsule(style: .circular)
                            .strokeBorder(
                                isPromptFocused
                                    ? Color(red: 0.42, green: 0.66, blue: 0.96).opacity(0.85)
                                    : Color.black.opacity(0.13),
                                lineWidth: 0.95
                            )
                    )

                HStack(spacing: 8) {
                    TextField("What should Safari look for?", text: $promptText,
                              prompt: Text("Describe a change…").foregroundStyle(Color(white: 0.45)))
                        .labelsHidden()
                        .textFieldStyle(.plain)
                        .focusEffectDisabled()
                        .font(.system(size: 14, weight: .regular))
                        .foregroundStyle(Color(white: 0.13))
                        .focused($isPromptFocused)
                        .disabled(analysisTask != nil)
                        .accessibilityLabel("What should Safari look for?")

                    if isAnalyzingPrompt {
                        ProgressView()
                            .progressViewStyle(.circular)
                            .controlSize(.small)
                            .scaleEffect(0.84)
                            .transition(.opacity.combined(with: .scale(scale: 0.85)))
                    }
                }
                .padding(.horizontal, 16)
            }
            .padding(2.5)
        }
        .frame(height: 43)
        .animation(.easeInOut(duration: 0.15), value: isPromptFocused)
    }

    // MARK: - Schedule Section (Collapsed Summary vs Expanded Manual Frequency + Time)

    @ViewBuilder
    private var scheduleSection: some View {
        if isEditingSchedule {
            VStack(alignment: .leading, spacing: 14) {
                HStack(spacing: 8) {
                    Text(isOneOff ? "Date" : "Frequency")
                        .font(.system(size: 14, weight: .regular))
                        .foregroundStyle(Color(white: 0.13))
                        .lineLimit(1)
                        .fixedSize()

                    Spacer(minLength: 8)

                    HStack(spacing: 6) {
                        scheduleModePicker

                        if isOneOff {
                            datePickerPill
                                .transition(.opacity)
                        } else {
                            manualFrequencyControls
                                .fixedSize()
                                .transition(.opacity)
                        }
                    }
                }
                .frame(height: NotifyMePill.height)

                if isOneOff || frequencyUnit.supportsSpecificTime {
                    HStack(spacing: 12) {
                        Text("Time")
                            .font(.system(size: 14, weight: .regular))
                            .foregroundStyle(Color(white: 0.13))
                            .lineLimit(1)
                            .fixedSize()

                        Spacer(minLength: 8)

                        timePickerPill
                    }
                    .transition(.opacity.combined(with: .move(edge: .top)))
                }

                Text(scheduleSummary)
                    .font(.system(size: 14, weight: .regular))
                    .foregroundStyle(Color(white: 0.42))
                    .fixedSize(horizontal: false, vertical: true)
                    .padding(.top, 2)
            }
            .transition(.opacity)
        } else {
            HStack(alignment: .firstTextBaseline, spacing: 7) {
                Text(scheduleSummary)
                    .font(.system(size: 14, weight: .regular))
                    .foregroundStyle(Color(white: 0.40))
                    .fixedSize(horizontal: false, vertical: true)

                Button {
                    withAnimation(.spring(response: 0.28, dampingFraction: 0.86)) {
                        isEditingSchedule = true
                    }
                } label: {
                    Text("Edit")
                        .font(.system(size: 14, weight: .medium))
                        .foregroundStyle(Color(red: 0.00, green: 0.46, blue: 0.96))
                        .lineLimit(1)
                        .fixedSize()
                }
                .buttonStyle(.plain)
            }
            .transition(.opacity)
        }
    }

    /// At (one check) / Every (repeating), drawn as a 26 pt pill like the interval box beside it.
    private var scheduleModePicker: some View {
        HStack(spacing: 0) {
            ForEach([true, false], id: \.self) { oneOff in
                let selected = isOneOff == oneOff
                Button {
                    withAnimation(.spring(response: 0.26, dampingFraction: 0.86)) { isOneOff = oneOff }
                } label: {
                    Text(oneOff ? "At" : "Every")
                        .font(.system(size: 13.5, weight: selected ? .medium : .regular))
                        .foregroundStyle(Color(white: selected ? 0.13 : 0.42))
                        .lineLimit(1)
                        .fixedSize()
                        .padding(.horizontal, 10)
                        .frame(height: NotifyMePill.height - 4)
                        .background {
                            if selected {
                                RoundedRectangle(cornerRadius: NotifyMePill.cornerRadius - 2, style: .continuous)
                                    .fill(Color.white)
                                    .shadow(color: .black.opacity(0.12), radius: 0.5, y: 0.5)
                                    .matchedGeometryEffect(id: "mode", in: modeNamespace)
                            }
                        }
                        .contentShape(Rectangle())
                }
                .buttonStyle(.plain)
                .accessibilityAddTraits(selected ? .isSelected : [])
            }
        }
        .padding(2)
        .background(NotifyMePill.background)
        .accessibilityElement(children: .contain)
        .accessibilityLabel("Check once or repeatedly")
    }

    private var manualFrequencyControls: some View {
        HStack(spacing: 6) {
            // Interval number box styled to match Safari's compact 26pt control pill
            ZStack {
                NotifyMePill.background

                if isIntervalFocused {
                    RoundedRectangle(cornerRadius: 7, style: .continuous)
                        .strokeBorder(
                            Color(red: 0.42, green: 0.66, blue: 0.96).opacity(0.85),
                            lineWidth: 1
                        )
                }

                TextField("1", text: $frequencyIntervalText)
                    .textFieldStyle(.plain)
                    .focusEffectDisabled()
                    .multilineTextAlignment(.center)
                    .font(.system(size: 13.5, weight: .regular).monospacedDigit())
                    .foregroundStyle(Color(white: 0.22))
                    .focused($isIntervalFocused)
                    .frame(width: 30)
                    .onKeyPress(.upArrow) {
                        frequencyIntervalText = "\(min(frequencyInterval + 1, 999))"
                        return .handled
                    }
                    .onKeyPress(.downArrow) {
                        frequencyIntervalText = "\(max(frequencyInterval - 1, 1))"
                        return .handled
                    }
            }
            .frame(width: 38, height: NotifyMePill.height)
            .contentShape(RoundedRectangle(cornerRadius: 7, style: .continuous))
            .onTapGesture {
                isIntervalFocused = true
            }

            Menu {
                Picker("Unit", selection: $frequencyUnit) {
                    ForEach(FrequencyUnit.allCases) { unit in
                        Text(frequencyInterval == 1 ? unit.singularLabel : unit.rawValue).tag(unit)
                    }
                }
                .pickerStyle(.inline)
                .labelsHidden()
            } label: {
                HStack(spacing: 6) {
                    Text(frequencyInterval == 1 ? frequencyUnit.singularLabel : frequencyUnit.rawValue)
                        .font(.system(size: 13.5, weight: .regular))
                        .foregroundStyle(Color(white: 0.22))
                    Image(systemName: "chevron.up.chevron.down")
                        .font(.system(size: 9, weight: .semibold))
                        .foregroundStyle(Color(white: 0.42))
                }
                .padding(.horizontal, 10)
                .frame(height: NotifyMePill.height)
                .background(NotifyMePill.background)
                .contentShape(RoundedRectangle(cornerRadius: NotifyMePill.cornerRadius, style: .continuous))
            }
            .menuStyle(.button)
            .buttonStyle(.plain)
            .menuIndicator(.hidden)
            .fixedSize()
            .accessibilityLabel("Frequency unit")
        }
    }

    private var datePickerPill: some View {
        NotifyMePillDatePicker(selection: $onceDate, elements: .yearMonthDay,
                               minimum: Calendar.current.startOfDay(for: .now))
            .background(NotifyMePill.background)
            .accessibilityLabel("Check date")
    }

    private var timePickerPill: some View {
        NotifyMePillDatePicker(selection: $scheduledTime, elements: .hourMinute, minimum: nil)
            .background(NotifyMePill.background)
            .accessibilityLabel("Check time")
    }

    // MARK: - Footer Bar

    private var footerBar: some View {
        HStack(spacing: 8) {
            if let deleteReminder, !showSavedToast {
                Button(role: .destructive) {
                    guard analysisTask == nil else { return }
                    do {
                        try deleteReminder()
                        onDone()
                    } catch {
                        withAnimation(.easeOut(duration: 0.18)) { errorMessage = error.localizedDescription }
                    }
                } label: {
                    secondaryButtonLabel("Delete", color: .red)
                }
                .buttonStyle(.plain)
                .disabled(analysisTask != nil)
                .padding(.leading, 22)
            }

            Spacer()

            if showSavedToast {
                Label("Alert scheduled", systemImage: "checkmark.circle.fill")
                    .font(.system(size: 13.5, weight: .medium))
                    .foregroundStyle(Color(white: 0.30))
                    .frame(height: 28)
                    .transition(.opacity)
            } else {
                footerButtons
            }
        }
    }

    private func secondaryButtonLabel(_ title: LocalizedStringKey, color: Color) -> some View {
        Text(title)
            .font(.system(size: 13.5, weight: .medium))
            .foregroundStyle(color)
            .frame(width: 72, height: 28)
            .background(Capsule(style: .circular).fill(Color.black.opacity(0.075)))
            .contentShape(Capsule(style: .circular))
    }

    private var footerButtons: some View {
        HStack(spacing: 8) {
            Button {
                analysisTask?.cancel()
                if showSavedToast {
                    onDone()
                } else {
                    onCancel()
                }
            } label: {
                secondaryButtonLabel("Cancel", color: Color(white: 0.12))
            }
            .buttonStyle(.plain)
            .keyboardShortcut(.cancelAction)

            Button(action: submit) {
                Text("Done")
                    .font(.system(size: 13.5, weight: .medium))
                    .foregroundStyle(canSubmit ? Color.white : Color.black.opacity(0.24))
                    .frame(width: 72, height: 28)
                    .background(
                        Capsule(style: .circular)
                            .fill(
                                canSubmit
                                    ? Color(red: 0.00, green: 0.48, blue: 1.00)
                                    : Color.black.opacity(0.032)
                            )
                    )
            }
            .buttonStyle(.plain)
            .disabled(!canSubmit)
            .keyboardShortcut(.defaultAction)
            .animation(.easeInOut(duration: 0.15), value: canSubmit)
        }
    }

    private func submit() {
        guard canSubmit else { return }
        isPromptFocused = false
        isIntervalFocused = false
        errorMessage = nil
        let description = promptText.trimmingCharacters(in: .whitespacesAndNewlines)
        let schedule = schedule
        withAnimation(.easeIn(duration: 0.12)) { isAnalyzingPrompt = true }
        analysisTask = Task { @MainActor in
            defer {
                withAnimation(.easeOut(duration: 0.2)) { isAnalyzingPrompt = false }
                analysisTask = nil
            }
            do {
                try await onSave(description, schedule)
                try Task.checkCancellation()
                withAnimation(.easeOut(duration: 0.2)) {
                    isAnalyzingPrompt = false
                    showSavedToast = true
                }
                try await Task.sleep(for: .seconds(1.8))
                onDone()
            } catch is CancellationError {
                return
            } catch {
                guard !Task.isCancelled else { return }
                withAnimation(.easeOut(duration: 0.18)) { errorMessage = error.localizedDescription }
            }
        }
    }
}

// MARK: - Schedule Pills

/// Shared look of the schedule controls: every control in a row is the same 26 pt gray pill.
enum NotifyMePill {
    static let height: CGFloat = 26
    static let cornerRadius: CGFloat = 7
    static var background: some View {
        RoundedRectangle(cornerRadius: cornerRadius, style: .continuous).fill(Color.black.opacity(0.055))
    }
}

/// An unbezeled AppKit date field inside a schedule pill (SwiftUI's `.field` style always draws its own white bezel).
struct NotifyMePillDatePicker: NSViewRepresentable {
    @Binding var selection: Date
    let elements: NSDatePicker.ElementFlags
    let minimum: Date?

    func makeNSView(context: Context) -> NSView {
        let picker = NSDatePicker()
        picker.datePickerStyle = .textField
        picker.datePickerElements = elements
        picker.isBezeled = false
        picker.isBordered = false
        picker.drawsBackground = false
        picker.focusRingType = .none
        picker.font = NSFont.monospacedDigitSystemFont(ofSize: 13.5, weight: .regular)
        picker.textColor = NSColor(white: 0.13, alpha: 1)
        picker.target = context.coordinator
        picker.action = #selector(Coordinator.changed(_:))
        picker.translatesAutoresizingMaskIntoConstraints = false
        let container = NSView()
        container.addSubview(picker)
        NSLayoutConstraint.activate([
            picker.leadingAnchor.constraint(equalTo: container.leadingAnchor, constant: 7),
            picker.trailingAnchor.constraint(equalTo: container.trailingAnchor, constant: -5),
            picker.centerYAnchor.constraint(equalTo: container.centerYAnchor, constant: 0.5),
        ])
        context.coordinator.picker = picker
        return container
    }

    func updateNSView(_ view: NSView, context: Context) {
        context.coordinator.parent = self
        guard let picker = context.coordinator.picker else { return }
        picker.minDate = minimum
        if picker.dateValue != selection { picker.dateValue = selection }
    }

    func sizeThatFits(_ proposal: ProposedViewSize, nsView: NSView, context: Context) -> CGSize? {
        let width = context.coordinator.picker?.fittingSize.width ?? 60
        return CGSize(width: ceil(width) + 12, height: NotifyMePill.height)
    }

    func makeCoordinator() -> Coordinator { Coordinator(parent: self) }

    final class Coordinator: NSObject {
        var parent: NotifyMePillDatePicker
        weak var picker: NSDatePicker?
        init(parent: NotifyMePillDatePicker) { self.parent = parent }
        @objc func changed(_ sender: NSDatePicker) { parent.selection = sender.dateValue }
    }
}

import SwiftUI
import UniformTypeIdentifiers
import Combine

// Facet 5 slice B2 — the LLM chat panel.
//
// The user types intent ("make the orange things red"); an LLM
// (Anthropic or Gemini) drives the agent verbs as tools against the
// LIVE scene through the viewport bridge's agentHandleToolCall — the
// AUTONOMY-ROUTED dispatcher, selected by the composer's Read/Propose/
// Apply chip.  EVERY model-requested tool call goes through it,
// `render` included since the 2026-07 per-session image-cache fix.
// The bridge's other entry point, agentHandleLine, is the separate
// ADMINISTRATIVE session the Agent (JSON-RPC) debug panel drives by
// hand; the chat driver uses it only for its own housekeeping
// (list_proposals / resolve_proposal, the one-time read_skill index
// fetch), never for a model-requested verb.
// All state + the turn driver live in ChatViewModel; this file is
// presentation only.
//
// RESTYLE NOTE (RISE UI redesign, left panel "AGENT TAB" — see
// /docs/gui and the approved design comp): the tab chrome, transcript
// bubbles, tool-call trace chips, the diff card (now ProposalCard.swift)
// and the composer below were restyled to the comp using Theme.swift
// tokens.  Every disabled()/help()/onDrop/gating predicate below is
// unchanged from the pre-restyle version — this pass touches
// presentation only, never the underlying gates.  ChatSettingsView
// (provider/model/API-key popover) is unchanged in this pass; only its
// trigger affordance moved into the restyled composer footer.
struct ChatPanel: View {
    @EnvironmentObject var viewModel: RenderViewModel
    @ObservedObject var chat: ChatViewModel
    @State private var showSettings = false
    /// True while a valid file drag hovers the input row — drives the
    /// highlight border below so a drop target is visually obvious
    /// (cheap `.onDrop(isTargeted:)` binding; no new pipeline).
    @State private var isDropTargeted = false

    var body: some View {
        VStack(alignment: .leading, spacing: 10) {
            ProposalsPanel(chat: chat)
            transcript
            errorAffordances
            attachmentErrorBanner
            pendingAttachmentStrip
            questionCard
            composer
        }
    }

    // MARK: - Transcript

    private var transcript: some View {
        ScrollViewReader { proxy in
            ScrollView {
                VStack(alignment: .leading, spacing: 15) {
                    if chat.transcript.isEmpty {
                        Text("Describe a scene change — e.g. “make the "
                             + "orange objects red”.")
                            .font(Theme.sans(12.5))
                            .foregroundColor(Theme.textDim)
                            .frame(maxWidth: .infinity, alignment: .center)
                            .padding(.top, 24)
                    }
                    ForEach(chat.transcript) { entry in
                        ChatTranscriptRow(entry: entry)
                            .id(entry.id)
                    }
                }
                .frame(maxWidth: .infinity, alignment: .leading)
                .padding(14)
            }
            // The transcript is the FLEXIBLE element of the agent column:
            // it absorbs all remaining vertical space (agentTabBody gives
            // the panel the full column height) and scrolls internally.
            // The old `maxHeight: 420` cap is why the panel once occupied
            // only the top half of the column.
            .frame(maxWidth: .infinity, minHeight: 220, maxHeight: .infinity)
            .background(Theme.bgPanel)
            .onChange(of: chat.transcript.count) { _, _ in
                if let last = chat.transcript.last {
                    proxy.scrollTo(last.id, anchor: .bottom)
                }
            }
        }
    }

    // MARK: - Error affordances

    /// Retry appears only for the retriable (Http-kind / network)
    /// failures; Reset after repeated HTTP 400s (honest poison
    /// scoping).  MaxTokens and IterationCap deliberately get NO retry
    /// button — their recovery is a new user message.
    @ViewBuilder
    private var errorAffordances: some View {
        if chat.retryAvailable || chat.resetOffered {
            HStack(spacing: 8) {
                if chat.retryAvailable {
                    pillButton(
                        "↻ Retry", tint: Theme.accentLight,
                        disabled: chat.isBusy || !viewModel.isSceneEditableForAgents
                    ) { chat.retry() }
                    .help("Retry the failed request — your message is kept and replays; no duplicate is recorded")
                }
                if chat.resetOffered {
                    pillButton(
                        "⌫ Reset conversation", tint: Theme.error,
                        disabled: chat.isBusy
                    ) { chat.resetConversation() }
                    .help("Drop the conversation history (keeps provider / model / keys)")
                }
                Spacer(minLength: 0)
            }
        }
    }

    // MARK: - Attachment banner + pending strip

    @ViewBuilder
    private var attachmentErrorBanner: some View {
        if let error = chat.attachmentError {
            HStack(alignment: .top, spacing: 6) {
                Text("⚠").foregroundColor(Theme.warn)
                Text(error)
                    .font(Theme.sans(11))
                    .foregroundColor(Theme.warn)
                Spacer(minLength: 4)
                Button {
                    chat.attachmentError = nil
                } label: {
                    Image(systemName: "xmark.circle.fill")
                        .foregroundColor(Theme.textDim)
                }
                .buttonStyle(.plain)
            }
        }
    }

    /// Pending-attachment thumbnail strip (Model-B F5 chat image
    /// attachments) — shows what will go out with the NEXT send.
    @ViewBuilder
    private var pendingAttachmentStrip: some View {
        if !chat.pendingAttachments.isEmpty {
            ScrollView(.horizontal, showsIndicators: false) {
                HStack(spacing: 6) {
                    ForEach(chat.pendingAttachments) { attachment in
                        ZStack(alignment: .topTrailing) {
                            Image(nsImage: attachment.thumbnail)
                                .resizable()
                                .aspectRatio(contentMode: .fill)
                                .frame(width: 40, height: 40)
                                .clipShape(RoundedRectangle(cornerRadius: 5))
                            Button {
                                chat.removePendingAttachment(attachment.id)
                            } label: {
                                Image(systemName: "xmark.circle.fill")
                                    .foregroundColor(.white)
                                    .background(Circle().fill(Color.black.opacity(0.6)))
                            }
                            .buttonStyle(.plain)
                            .offset(x: 4, y: -4)
                        }
                    }
                }
                .padding(.vertical, 2)
            }
        }
    }

    // MARK: - Clarifying question (`ask_user`, stage 1b)

    /// The answer card, shown ABOVE the composer exactly while
    /// `chat.pendingQuestion` is set (i.e. while `driveTurn` is suspended
    /// awaiting an answer — see `ChatViewModel.handleAskUserToolCall`).
    /// The question's own transcript row (`.question` kind, appended at
    /// the same moment) stays visible in the scrollback above this card —
    /// this is the LIVE answer affordance, not a duplicate of that row.
    @ViewBuilder
    private var questionCard: some View {
        if let question = chat.pendingQuestion {
            AskUserCard(chat: chat, question: question)
        }
    }

    // MARK: - Composer

    /// Input row (attach / text / send-or-stop) + a footer row with the
    /// provider/model chip, capability caption, and the settings gear —
    /// restyled to the comp's composer.  Send / typing are additionally
    /// gated on the scene being editable (B2 review round 1): during a
    /// production render, tool calls would mutate Scene state the
    /// render workers read off-main.  Drag-and-drop an image file
    /// straight onto the input row attaches it — the same accept/
    /// downscale/cap pipeline as the paperclip picker.
    ///
    /// Stage 1b: also gated on `chat.pendingQuestion == nil` — `chat.isBusy`
    /// is already true for the whole time a question is pending (the
    /// driver Task hasn't returned; it's suspended awaiting the answer),
    /// so this duplicates the effect of that check, but states the intent
    /// directly: the composer must not let the user start a SECOND
    /// message while the FIRST is paused on a question — that would fork
    /// the turn, and the answer card above is the one place the user
    /// should be typing right now.
    private var composer: some View {
        VStack(alignment: .leading, spacing: 9) {
            HStack(spacing: 8) {
                Button {
                    chat.attachImageFiles()
                } label: {
                    Image(systemName: "paperclip")
                        .imageScale(.medium)
                }
                .buttonStyle(.plain)
                .foregroundColor(Theme.textFaint)
                .disabled(chat.isBusy || viewModel.viewportBridge == nil
                          || !viewModel.isSceneEditableForAgents
                          || chat.pendingQuestion != nil
                          || chat.pendingAttachments.count >= RISEAgentChatBridge.maxLiveUserImages)
                .help("Attach reference image(s) — up to "
                      + "\(RISEAgentChatBridge.maxLiveUserImages) per message")

                TextField(
                    "", text: $chat.inputText,
                    prompt: Text(chat.pendingQuestion != nil
                                 ? "Answer the question above…"
                                 : "Ask the agent — reads, edits, validates, renders…")
                        .foregroundColor(Theme.textDim)
                )
                .textFieldStyle(.plain)
                .font(Theme.sans(12.5))
                .foregroundColor(Theme.textPrimary)
                .onSubmit { chat.send() }
                .disabled(chat.isBusy || viewModel.viewportBridge == nil
                          || !viewModel.isSceneEditableForAgents
                          || chat.pendingQuestion != nil)

                if chat.isBusy {
                    ProgressView()
                        .controlSize(.small)
                        .scaleEffect(0.7)
                    Button {
                        chat.requestStop()
                    } label: {
                        Image(systemName: "stop.fill")
                    }
                    .buttonStyle(.plain)
                    .foregroundColor(Theme.error)
                    .help("Stop now — aborts an in-flight request; pending "
                          + "tool calls are reported to the model as cancelled")
                } else {
                    Button {
                        chat.send()
                    } label: {
                        HStack(spacing: 5) {
                            Text("Send")
                            Text("⌘↵").foregroundColor(Theme.accentLight.opacity(0.65))
                        }
                        .font(Theme.sans(11.5, .semibold))
                        .padding(.horizontal, 12)
                        .padding(.vertical, 6)
                    }
                    .buttonStyle(.plain)
                    .foregroundColor(Theme.accentLight)
                    .background(Theme.accent.opacity(0.16), in: RoundedRectangle(cornerRadius: 7))
                    .disabled(viewModel.viewportBridge == nil
                              || !viewModel.isSceneEditableForAgents
                              || chat.pendingQuestion != nil
                              || (chat.inputText.trimmingCharacters(
                                     in: .whitespacesAndNewlines).isEmpty
                                  && chat.pendingAttachments.isEmpty))
                    .help(viewModel.isSceneEditableForAgents
                          ? "Send this request to the model"
                          : "Chat is disabled while a production render is "
                            + "running — wait for it to finish")
                }
            }
            .padding(.horizontal, 8)
            .padding(.vertical, 6)
            .background(Theme.bgWell, in: RoundedRectangle(cornerRadius: 10))
            .overlay(
                RoundedRectangle(cornerRadius: 10)
                    .stroke(isDropTargeted ? Theme.accent : Theme.borderLight,
                            lineWidth: isDropTargeted ? 2 : 1)
            )
            .onDrop(of: [.fileURL], isTargeted: $isDropTargeted) { providers in
                Self.loadDroppedURLs(providers) { urls in
                    chat.handleDroppedFileURLs(urls)
                }
                return true
            }

            composerFooter
        }
    }

    private var composerFooter: some View {
        HStack(spacing: 7) {
            Button {
                showSettings = true
            } label: {
                HStack(spacing: 4) {
                    Text("\(chat.provider.displayName) \(chat.modelId)")
                        .lineLimit(1)
                        .truncationMode(.middle)
                    Text("▾").foregroundColor(Theme.textGhost)
                }
            }
            .buttonStyle(.plain)
            .foregroundColor(Theme.textFaint)
            .padding(.horizontal, 8)
            .padding(.vertical, 3)
            .overlay(RoundedRectangle(cornerRadius: 5).stroke(Theme.borderLight, lineWidth: 1))

            Text("sees scene + framebuffer")
                .foregroundColor(Theme.textDim)
                .padding(.horizontal, 8)
                .padding(.vertical, 3)
                .overlay(RoundedRectangle(cornerRadius: 5).stroke(Theme.borderLight, lineWidth: 1))

            Spacer(minLength: 4)

            autonomySelector

            Button {
                showSettings = true
            } label: {
                Image(systemName: "gearshape")
            }
            .buttonStyle(.plain)
            .foregroundColor(Theme.textDim)
            .help("Provider, model, and API-key settings")
            .popover(isPresented: $showSettings, arrowEdge: .trailing) {
                ChatSettingsView(chat: chat)
            }
        }
        .font(Theme.mono(10.5))
    }

    // MARK: - Agent autonomy selector (2026-07 GUI composer chips)

    /// The comp's L0/L1/L2 chips — "Read" / "Propose" / "Apply".  Each
    /// level maps 1:1 to `RISEAgentAutonomyLevel` (RISEViewportBridge.h);
    /// the `.help` text states EXACTLY what the level does — see that
    /// header's doc for the underlying routing this description must stay
    /// truthful to.
    private var autonomySelector: some View {
        HStack(spacing: 4) {
            autonomyChip("Read", level: .read,
                         help: "Read: agent can read the scene and render, never edit.")
            autonomyChip("Propose", level: .propose,
                         help: "Propose: edits are staged as proposals for your review.")
            autonomyChip("Apply", level: .apply,
                         help: "Apply: edits apply directly — still one undo step each.")
        }
    }

    private func autonomyChip(_ title: String, level: RISEAgentAutonomyLevel,
                               help: String) -> some View {
        let isActive = chat.autonomyLevel == level
        return Button {
            chat.setAutonomyLevel(level)
        } label: {
            Text(title)
                .font(Theme.mono(10, isActive ? .semibold : .regular))
        }
        .buttonStyle(.plain)
        .foregroundColor(isActive ? Theme.accentLight : Theme.textDim)
        .help(help)
    }

    // MARK: - Shared pill button

    private func pillButton(_ title: String, tint: Color, disabled: Bool,
                             action: @escaping () -> Void) -> some View {
        Button(action: action) {
            Text(title)
                .font(Theme.sans(11))
                .padding(.horizontal, 10)
                .padding(.vertical, 5)
        }
        .buttonStyle(.plain)
        .foregroundColor(disabled ? Theme.textDisabled : tint)
        .overlay(RoundedRectangle(cornerRadius: 6).stroke(Theme.borderStrong, lineWidth: 1))
        .disabled(disabled)
    }

    /// Resolve a drop's NSItemProviders to file URLs off-main (the
    /// provider loading API is completion-handler based, not async/
    /// await), then hop back to main to hand them to the view model —
    /// ChatViewModel is @MainActor, like the rest of this file's state.
    private static func loadDroppedURLs(
        _ providers: [NSItemProvider], completion: @escaping ([URL]) -> Void
    ) {
        let group = DispatchGroup()
        var urls: [URL] = []
        let lock = NSLock()
        for provider in providers {
            guard provider.hasItemConformingToTypeIdentifier(UTType.fileURL.identifier) else { continue }
            group.enter()
            _ = provider.loadObject(ofClass: URL.self) { url, _ in
                defer { group.leave() }
                if let url, url.isFileURL {
                    lock.lock()
                    urls.append(url)
                    lock.unlock()
                }
            }
        }
        group.notify(queue: .main) {
            completion(urls)
        }
    }
}

/// Secure-MCP slice 5c: the pending-proposals list — an external MCP
/// client's staged edits, approved/rejected here through the
/// ADMINISTRATIVE dispatcher (ChatViewModel.resolveProposal →
/// agentHandleLine, NOT the external server and not the tool-call
/// sessions).
/// Restyled per the redesign comp: proposals render inline as full diff
/// cards (ProposalCard.swift) rather than a collapsible summary list —
/// the comp shows the proposal as part of the natural conversation
/// flow, not tucked behind a disclosure toggle.  Present regardless of
/// whether external hosting is CURRENTLY on — a proposal already staged
/// stays visible/resolvable even after the toggle is switched off (the
/// queue lives on the controller, not on the hosted-server connection).
private struct ProposalsPanel: View {
    @ObservedObject var chat: ChatViewModel

    /// Poll cadence — cheap (a single synchronous in-process
    /// HandleLine call against the controller's in-memory queue), so a
    /// sub-second interval is fine; matches the RenderViewModel Timer
    /// pattern used elsewhere in this app rather than a Combine/async-
    /// sleep loop.
    private static let pollInterval: TimeInterval = 1.0

    var body: some View {
        Group {
            if !chat.pendingProposals.isEmpty {
                VStack(alignment: .leading, spacing: 6) {
                    ForEach(chat.pendingProposals) { proposal in
                        VStack(alignment: .leading, spacing: 6) {
                            ProposalDiffCard(chat: chat, proposal: proposal)
                            if proposal.status == "pending" {
                                HStack(spacing: 6) {
                                    Text("↺").foregroundColor(Theme.accentSoft)
                                    Text("joins the shared undo history — one step")
                                        .foregroundColor(Theme.textDim)
                                }
                                .font(Theme.mono(10.5))
                            }
                        }
                    }
                }
            }
        }
        .onAppear { chat.refreshProposals() }
        .onReceive(Timer.publish(every: Self.pollInterval, on: .main, in: .common).autoconnect()) { _ in
            chat.refreshProposals()
        }
    }
}

/// One transcript row, styled by kind per the redesign comp:
///   - `.user`: a right-aligned bubble (Theme.bgBubbleUser).
///   - `.assistant`: plain left-aligned narration text.
///   - `.toolActivity`: a compact hairline-bordered "trace chip".
///   - `.error` / `.notice`: unchanged in spirit, restyled to tokens.
///   - `.question` (stage 1b): assistant-style narration with a small
///     accent "?" marker — an `ask_user` question, scannable in history.
private struct ChatTranscriptRow: View {
    let entry: ChatViewModel.Entry

    /// GUI stage 2: whether THIS row's disclosure (a `.thinking` row,
    /// or a `.toolActivity` row that has `detailText`) is currently
    /// expanded — seeded once from `entry.isExpandedByDefault` at
    /// row-init time (see the custom `init` below), then purely local
    /// UI state the user can toggle either way afterward.  Unused for
    /// every other row kind.
    @State private var isExpanded: Bool

    init(entry: ChatViewModel.Entry) {
        self.entry = entry
        _isExpanded = State(initialValue: entry.isExpandedByDefault)
    }

    /// Matches the comp's "max-width:86%" bubble constraint against
    /// the fixed 404pt left-panel width (404 − 2×14 padding ≈ 376pt
    /// content column; 86% of that ≈ 320pt).
    private static let userBubbleMaxWidth: CGFloat = 320

    var body: some View {
        switch entry.kind {
        case .user:
            userBubble
        case .assistant:
            assistantText
        case .toolActivity:
            toolActivityRow
        case .thinking:
            thinkingRow
        case .error:
            errorRow
        case .notice:
            noticeRow
        case .question:
            questionRow
        }
    }

    private var userBubble: some View {
        VStack(alignment: .trailing, spacing: 6) {
            if !entry.attachmentThumbnails.isEmpty {
                HStack(spacing: 4) {
                    ForEach(Array(entry.attachmentThumbnails.enumerated()), id: \.offset) { _, thumb in
                        Image(nsImage: thumb)
                            .resizable()
                            .aspectRatio(contentMode: .fill)
                            .frame(width: 32, height: 32)
                            .clipShape(RoundedRectangle(cornerRadius: 4))
                    }
                }
            }
            if !entry.text.isEmpty {
                Text(entry.text)
                    .font(Theme.sans(12.5))
                    .foregroundColor(Theme.textPrimary)
                    .lineSpacing(3)
                    .textSelection(.enabled)
                    .padding(.horizontal, 13)
                    .padding(.vertical, 10)
                    .background(Theme.bgBubbleUser)
                    .clipShape(UnevenRoundedRectangle(
                        topLeadingRadius: 12, bottomLeadingRadius: 12,
                        bottomTrailingRadius: 4, topTrailingRadius: 12))
                    .frame(maxWidth: Self.userBubbleMaxWidth, alignment: .trailing)
            }
        }
        .frame(maxWidth: .infinity, alignment: .trailing)
    }

    private var assistantText: some View {
        Text(entry.text)
            .font(Theme.sans(12.5))
            .foregroundColor(Theme.textSecondary)
            .lineSpacing(6)
            .textSelection(.enabled)
            .frame(maxWidth: .infinity, alignment: .leading)
    }

    /// Stage 1b (clarifying-questions): an `ask_user` question — styled
    /// like `.assistant` narration (same font/color/line-spacing) but
    /// with a small accent "?" badge in front, so a question stands out
    /// from ordinary narration when scanning back through history without
    /// looking as loud as `.error`.
    private var questionRow: some View {
        HStack(alignment: .top, spacing: 7) {
            Text("?")
                .font(Theme.sans(9.5, .bold))
                .foregroundColor(Theme.bgPanel)
                .frame(width: 14, height: 14)
                .background(Circle().fill(Theme.accentSoft))
            Text(entry.text)
                .font(Theme.sans(12.5))
                .foregroundColor(Theme.textSecondary)
                .lineSpacing(6)
                .textSelection(.enabled)
        }
        .frame(maxWidth: .infinity, alignment: .leading)
    }

    /// The comp's compact "trace chip" label with the leading "→ "
    /// stripped — shared by the plain chip and the disclosure variant
    /// below so both read identically at a glance.
    private var traceChipLabel: String {
        entry.text.hasPrefix("→ ") ? String(entry.text.dropFirst(2)) : entry.text
    }

    /// The comp's compact "trace chip" — one per tool call.  The comp
    /// merges several sequential verbs into a single chip with a
    /// grammar-version/error-count trailer ("grammar v2.3 · 0 errors");
    /// ChatViewModel records one `.toolActivity` entry per call and
    /// exposes no grammar/error-count data, so each tool call renders
    /// its own chip here instead of a fabricated merged trailer.
    private var traceChip: some View {
        HStack(spacing: 7) {
            Text("✓").foregroundColor(Theme.success)
            Text(traceChipLabel)
            Spacer(minLength: 0)
        }
        .font(Theme.mono(10.5))
        .foregroundColor(Theme.textMuted)
        .padding(.horizontal, 10)
        .padding(.vertical, 6)
        .overlay(RoundedRectangle(cornerRadius: 7).stroke(Theme.borderHairline, lineWidth: 1))
    }

    /// GUI stage 2: the trace chip PLUS an expandable disclosure once
    /// the call's result has landed and `entry.detailText` (args +
    /// result, capped) is set — before that (the brief dispatch-time
    /// window, or a call the driver abandoned mid-turn) this is
    /// byte-identical to the plain `traceChip` above: SAME one-line
    /// density, no new always-visible chrome.
    private var toolActivityRow: some View {
        VStack(alignment: .leading, spacing: 5) {
            if let detail = entry.detailText, !detail.isEmpty {
                Button {
                    isExpanded.toggle()
                } label: {
                    HStack(spacing: 7) {
                        Text("✓").foregroundColor(Theme.success)
                        Text(traceChipLabel)
                        Spacer(minLength: 0)
                        Image(systemName: isExpanded ? "chevron.down" : "chevron.right")
                            .font(.system(size: 8))
                    }
                    .font(Theme.mono(10.5))
                    .foregroundColor(Theme.textMuted)
                    .padding(.horizontal, 10)
                    .padding(.vertical, 6)
                    .overlay(RoundedRectangle(cornerRadius: 7).stroke(Theme.borderHairline, lineWidth: 1))
                }
                .buttonStyle(.plain)

                if isExpanded {
                    Text(detail)
                        .font(Theme.mono(9.5))
                        .foregroundColor(Theme.textMuted)
                        .textSelection(.enabled)
                        .padding(8)
                        .frame(maxWidth: .infinity, alignment: .leading)
                        .background(Theme.bgPanel, in: RoundedRectangle(cornerRadius: 6))
                }
            } else {
                traceChip
            }
        }
    }

    /// GUI stage 2: a dim, collapsed-by-default disclosure for the
    /// model's reasoning text — collapsed shows a word-count summary
    /// only (no chrome beyond the chevron), expanded shows the full
    /// text in a smaller secondary-styled, selectable view.  Initial
    /// state comes from `entry.isExpandedByDefault`, driven by the
    /// "Detailed transcript" setting at append time.
    private var thinkingRow: some View {
        let wordCount = entry.text.split(whereSeparator: { $0.isWhitespace }).count
        return VStack(alignment: .leading, spacing: 4) {
            Button {
                isExpanded.toggle()
            } label: {
                HStack(spacing: 5) {
                    Image(systemName: isExpanded ? "chevron.down" : "chevron.right")
                        .font(.system(size: 8))
                    Text(isExpanded ? "Thinking" : "Thinking (\(wordCount) word\(wordCount == 1 ? "" : "s"))")
                }
                .font(Theme.sans(11).italic())
                .foregroundColor(Theme.textDim)
            }
            .buttonStyle(.plain)

            if isExpanded {
                Text(entry.text)
                    .font(Theme.sans(11))
                    .foregroundColor(Theme.textDim)
                    .lineSpacing(4)
                    .textSelection(.enabled)
                    .padding(.leading, 13)
            }
        }
        .frame(maxWidth: .infinity, alignment: .leading)
    }

    private var errorRow: some View {
        HStack(alignment: .top, spacing: 6) {
            Text("⚠").foregroundColor(Theme.error)
            Text(entry.text)
                .font(Theme.sans(12.5))
                .foregroundColor(Theme.error)
                .textSelection(.enabled)
        }
    }

    private var noticeRow: some View {
        Text(entry.text)
            .font(Theme.sans(12.5).italic())
            .foregroundColor(Theme.textDim)
    }
}

/// Stage 1b (clarifying-questions): the `ask_user` answer card — shown
/// above the composer exactly while `chat.pendingQuestion != nil` (see
/// `ChatPanel.questionCard`).  One tap on an option button, or Send on
/// the freeform field, answers the question, which resumes the driver's
/// suspended continuation (`ChatViewModel.answerQuestion(option:)` /
/// `answerQuestion(freeform:)`) — the card disappears on the next
/// publish (`pendingQuestion` goes back to nil inside
/// `resumePendingQuestion`), so there is no local "answered" state to
/// track here beyond the freeform text field itself.
private struct AskUserCard: View {
    @ObservedObject var chat: ChatViewModel
    let question: ChatViewModel.PendingQuestion
    @State private var freeformText: String = ""

    var body: some View {
        VStack(alignment: .leading, spacing: 9) {
            HStack(spacing: 6) {
                Text("?")
                    .font(Theme.sans(10, .bold))
                    .foregroundColor(Theme.bgPanel)
                    .frame(width: 15, height: 15)
                    .background(Circle().fill(Theme.accent))
                Text("Waiting for your answer")
                    .font(Theme.sans(10.5).italic())
                    .foregroundColor(Theme.textDim)
                Spacer(minLength: 0)
            }

            Text(question.question)
                .font(Theme.sans(12.5))
                .foregroundColor(Theme.textPrimary)
                .lineSpacing(3)
                .textSelection(.enabled)
                .fixedSize(horizontal: false, vertical: true)

            if !question.options.isEmpty {
                VStack(alignment: .leading, spacing: 6) {
                    ForEach(Array(question.options.enumerated()), id: \.offset) { _, option in
                        Button {
                            chat.answerQuestion(option: option)
                        } label: {
                            Text(option)
                                .font(Theme.sans(11.5, .medium))
                                .padding(.horizontal, 12)
                                .padding(.vertical, 6)
                                .frame(maxWidth: .infinity, alignment: .leading)
                        }
                        .buttonStyle(.plain)
                        .foregroundColor(Theme.accentLight)
                        .background(Theme.accent.opacity(0.14), in: RoundedRectangle(cornerRadius: 7))
                        .overlay(RoundedRectangle(cornerRadius: 7)
                            .stroke(Theme.accent.opacity(0.35), lineWidth: 1))
                    }
                }
            }

            if question.allowFreeform {
                HStack(spacing: 6) {
                    TextField(
                        "", text: $freeformText,
                        prompt: Text(question.options.isEmpty
                                     ? "Type your answer…" : "Or type your own answer…")
                            .foregroundColor(Theme.textDim)
                    )
                    .textFieldStyle(.plain)
                    .font(Theme.sans(12))
                    .foregroundColor(Theme.textPrimary)
                    .padding(.horizontal, 9)
                    .padding(.vertical, 6)
                    .background(Theme.bgWell, in: RoundedRectangle(cornerRadius: 6))
                    .overlay(RoundedRectangle(cornerRadius: 6).stroke(Theme.borderLight, lineWidth: 1))
                    .onSubmit(submitFreeform)

                    Button("Send", action: submitFreeform)
                        .buttonStyle(.plain)
                        .font(Theme.sans(11, .semibold))
                        .padding(.horizontal, 11)
                        .padding(.vertical, 6)
                        .foregroundColor(Theme.accentLight)
                        .background(Theme.accent.opacity(0.16), in: RoundedRectangle(cornerRadius: 6))
                        .disabled(freeformText.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty)
                }
            }
        }
        .padding(11)
        .background(Theme.bgCard, in: RoundedRectangle(cornerRadius: 10))
        .overlay(RoundedRectangle(cornerRadius: 10).stroke(Theme.accent.opacity(0.3), lineWidth: 1))
    }

    private func submitFreeform() {
        chat.answerQuestion(freeform: freeformText)
        freeformText = ""
    }
}

/// Provider / model / API-key settings popover.
///
/// Provider + model apply together via the Apply button; when a
/// conversation exists, applying CONFIRMS first because switching
/// resets the transcript (assistant turns are provider-native JSON
/// and cannot cross providers — the C++ loop's documented rule, which
/// also holds when re-selecting the same provider).
///
/// The API key is written to the macOS Keychain (service "RISE Agent
/// Chat", account = provider name).  The field is write-only: it
/// never displays the stored key, and nothing here logs it.  At use
/// time resolution is Keychain first, then the provider's environment
/// variable — the caption below shows WHICH source is active.
struct ChatSettingsView: View {
    @EnvironmentObject var viewModel: RenderViewModel
    @ObservedObject var chat: ChatViewModel

    /// GUI stage 2: the transcript verbosity toggle — SAME UserDefaults
    /// key ChatViewModel's `detailedTranscriptEnabled` reads (see its
    /// doc).  Default false (compact): `.thinking` rows append
    /// collapsed and tool rows stay one line, matching today's density.
    /// True (detailed): new `.thinking` rows append pre-expanded. Only
    /// affects rows appended AFTER the toggle changes — it does not
    /// retroactively re-collapse/re-expand anything already in the
    /// transcript.
    @AppStorage("agentChatDetailedTranscript") private var detailedTranscript = false

    /// GUI stage 3 (prompt triage) — SAME UserDefaults keys
    /// `ChatViewModel`'s `triageEnabled`/`triageProvider`/`triageModelId`
    /// read (see those properties' doc). `triageProviderRaw` stores the
    /// provider's rawValue directly (matching the Picker's `.tag`) rather
    /// than an `AgentChatProviderChoice`, since `@AppStorage` needs a
    /// directly-storable type.
    @AppStorage("agentChatTriageEnabled") private var triageEnabled = false
    @AppStorage("agentChatTriageProvider") private var triageProviderRaw = "local"
    @AppStorage("agentChatTriageModel") private var triageModel = ""

    @State private var draftProvider: AgentChatProviderChoice = .openai
    @State private var draftModelId: String = ""
    @State private var draftKey: String = ""
    @State private var confirmSwitch = false
    @State private var keySaveNotice: String? = nil

    /// The picker shows/edits `draftProvider`, but the running chat
    /// (resolveApiKey, the turn driver) always talks to
    /// `chat.provider` — the last APPLIED selection.  Saving a key
    /// while these differ is common (pick Gemini, paste its key,
    /// Save) and entirely valid — key ops intentionally follow the
    /// picker, not Apply — but the chat itself keeps using the old
    /// provider until Apply is pressed.  Surface that explicitly so
    /// "I saved a Gemini key and chat still isn't using it" reads as
    /// "click Apply" rather than "the save didn't work".
    private var draftDiffersFromApplied: Bool { draftProvider != chat.provider }

    var body: some View {
        VStack(alignment: .leading, spacing: 10) {
            Text("Chat Settings")
                .font(.caption)
                .fontWeight(.semibold)
                .foregroundColor(.secondary)

            // Menu style, not segmented: five providers' display names
            // ("Grok (xAI)", "Local (Ollama)", ...) far exceed the
            // popover's 300pt width as segments -- the segmented control
            // overflowed the frame and made the whole popover unreadable
            // (user-reported when providers 4+5 landed).  A menu scales
            // to any provider count at constant width.
            Picker("Provider", selection: $draftProvider) {
                ForEach(AgentChatProviderChoice.allCases) { p in
                    Text(p.displayName).tag(p)
                }
            }
            .pickerStyle(.menu)
            .labelsHidden()
            .onChange(of: draftProvider) { _, newProvider in
                // Follow the picker with the provider's own stored
                // model id (each provider remembers its own).
                draftModelId = chat.storedModelId(for: newProvider)
                draftKey = ""
                keySaveNotice = nil
            }

            VStack(alignment: .leading, spacing: 2) {
                Text("Model")
                    .font(.caption2)
                    .foregroundColor(.secondary)
                TextField(draftProvider.defaultModelId, text: $draftModelId)
                    .textFieldStyle(.roundedBorder)
                    .font(.system(.caption, design: .monospaced))
                Text("Blank uses the default (\(draftProvider.defaultModelId)).")
                    .font(.caption2)
                    .foregroundColor(.secondary)
            }

            HStack {
                Button("Apply") {
                    if chat.hasConversation { confirmSwitch = true }
                    else { applySelection() }
                }
                .help("Apply provider + model.  Switching resets the conversation.")
                Spacer()
            }
            .alert("Switch provider or model?", isPresented: $confirmSwitch) {
                Button("Switch & Reset", role: .destructive) { applySelection() }
                Button("Cancel", role: .cancel) {}
            } message: {
                Text("Conversation history cannot cross providers or models — "
                     + "applying resets the chat.")
            }

            if draftDiffersFromApplied {
                Text("\(Image(systemName: "arrow.uturn.left")) Chat is currently "
                     + "using \(chat.provider.displayName) — click Apply above to "
                     + "switch it to \(draftProvider.displayName).")
                    .font(.caption2)
                    .foregroundColor(.orange)
                    .fixedSize(horizontal: false, vertical: true)
            }

            Divider()

            if draftProvider.requiresApiKey {
                VStack(alignment: .leading, spacing: 2) {
                    Text("API key — \(draftProvider.displayName)")
                        .font(.caption2)
                        .foregroundColor(.secondary)
                    SecureField("Paste key (stored in Keychain)", text: $draftKey)
                        .textFieldStyle(.roundedBorder)
                        .font(.caption)
                    HStack {
                        Button("Save Key") {
                            switch chat.saveApiKey(draftKey, for: draftProvider) {
                            case .saved:
                                keySaveNotice = nil
                                draftKey = ""
                            case .emptyInput:
                                // No-op, not a delete — Clear Key owns
                                // deletion.  Hint instead of silently
                                // doing nothing.
                                keySaveNotice = "Enter a key first, or use Clear Key to remove one."
                            case .keychainError:
                                keySaveNotice = "Keychain write failed."
                            }
                        }
                        .disabled(draftKey.trimmingCharacters(
                            in: .whitespacesAndNewlines).isEmpty)
                        .help("Store in the macOS Keychain (service “RISE Agent Chat”) "
                              + "for \(draftProvider.displayName)")
                        Button("Clear Key") {
                            keySaveNotice = chat.clearApiKey(for: draftProvider)
                                ? nil : "Keychain delete failed."
                            draftKey = ""
                        }
                        .disabled(chat.keySource(for: draftProvider) != .keychain)
                        .help("Delete this provider's key from the Keychain")
                        Spacer()
                    }
                    if let notice = keySaveNotice {
                        Text(notice)
                            .font(.caption2)
                            .foregroundColor(.orange)
                    }
                    // Which source would be used for THIS provider (the
                    // one shown above / being edited here) RIGHT NOW —
                    // never the key itself.  Resolution: Keychain first,
                    // then each environment fallback in order.  Recomputed
                    // on every keyStateEpoch bump (save/clear) so it never
                    // lags a successful write.
                    Text("Active source: \(chat.keySource(for: draftProvider).label)"
                         + " · Keychain first, then "
                         + "\(draftProvider.apiKeyEnvVars.joined(separator: " or ")).")
                        .font(.caption2)
                        .foregroundColor(.secondary)
                        .fixedSize(horizontal: false, vertical: true)
                        .id(chat.keyStateEpoch)
                }
            } else {
                // .local is keyless by design — no key prompt, no
                // Keychain storage.  Show the resolved endpoint instead
                // so the user knows where the chat is pointing, plus a
                // hint that a local server has to actually be running.
                VStack(alignment: .leading, spacing: 2) {
                    Text("Endpoint — \(draftProvider.displayName)")
                        .font(.caption2)
                        .foregroundColor(.secondary)
                    Text(AgentChatProviderChoice.localResolvedEndpoint)
                        .font(.system(.caption, design: .monospaced))
                        .textSelection(.enabled)
                        // The URL is ~43 chars of monospace -- borderline at
                        // the popover's 300pt.  Wrap rather than clip/expand
                        // (an env-override URL can be arbitrarily long).
                        .fixedSize(horizontal: false, vertical: true)
                    Text("No API key needed. Requires a running local server, e.g. "
                         + "`ollama serve`. Override the endpoint with the "
                         + "RISE_LOCAL_LLM_BASE_URL environment variable before launch.")
                        .font(.caption2)
                        .foregroundColor(.secondary)
                        .fixedSize(horizontal: false, vertical: true)
                }
            }

            Divider()

            Button(role: .destructive) {
                chat.resetConversation()
            } label: {
                Label("Reset conversation", systemImage: "trash")
            }
            .disabled(!chat.hasConversation)
            .help("Drop the conversation history (keeps provider / model / keys)")

            Divider()

            // GUI stage 3 (prompt triage): opt-in, lightweight-model
            // pre-pass over the FIRST message of a fresh conversation —
            // see ChatViewModel.runTriage's doc for the full mechanics.
            // Off by default.
            VStack(alignment: .leading, spacing: 4) {
                Text("Prompt triage")
                    .font(.caption2)
                    .foregroundColor(.secondary)
                Toggle("Prompt triage (ask clarifying questions first)",
                       isOn: $triageEnabled)
                    .toggleStyle(.checkbox)
                    .font(.caption)
                    .help("Before the FIRST message of a new conversation, ask a "
                          + "cheap/fast model whether your brief is ambiguous in a "
                          + "way that matters (subject, setting, mood/lighting) and "
                          + "let it ask up to two clarifying questions — or silently "
                          + "add context — before the main model sees it. Skipped "
                          + "for attachments and every later message. Off by "
                          + "default.")

                if triageEnabled {
                    VStack(alignment: .leading, spacing: 2) {
                        Text("Triage provider")
                            .font(.caption2)
                            .foregroundColor(.secondary)
                        Picker("", selection: $triageProviderRaw) {
                            ForEach(AgentChatProviderChoice.allCases) { p in
                                Text(p.displayName).tag(p.rawValue)
                            }
                        }
                        .pickerStyle(.menu)
                        .labelsHidden()
                        // A model id is provider-specific; carrying one across a
                        // provider switch is exactly the shipped 404 bug (local
                        // "qwen3.6:27b" sent to the Google API).  Clear the field
                        // on switch so the provider's own default applies.
                        .onChange(of: triageProviderRaw) { _, _ in
                            triageModel = ""
                        }

                        Text("Triage model")
                            .font(.caption2)
                            .foregroundColor(.secondary)
                        TextField(triageProviderRaw == "local"
                                      ? "qwen3.6:27b (default)"
                                      : "provider default",
                                  text: $triageModel)
                            .textFieldStyle(.roundedBorder)
                            .font(.system(.caption, design: .monospaced))
                    }
                    .padding(.leading, 2)

                    Text("Pick something cheap and fast — this runs before every "
                         + "new conversation's first reply. Local is $0; a saved "
                         + "Keychain key or environment variable is used for a "
                         + "hosted triage provider, same as the main chat.")
                        .font(.caption2)
                        .foregroundColor(.secondary)
                        .fixedSize(horizontal: false, vertical: true)
                }
            }

            Divider()

            // Eval-harness E1: chat trajectory recording (default ON).
            VStack(alignment: .leading, spacing: 4) {
                Text("Diagnostics")
                    .font(.caption2)
                    .foregroundColor(.secondary)
                Toggle("Record chat trajectories", isOn: Binding(
                    get: { chat.recordTrajectories },
                    set: { newValue in chat.setRecordTrajectories(newValue) }
                ))
                .toggleStyle(.checkbox)
                .font(.caption)
                .help("Write a per-session JSONL log under "
                      + chat.trajectoryDirectory
                      + " (system prompt, each request/response, tool calls, "
                      + "tokens, timings).  API-key-shaped content is always "
                      + "redacted regardless of this setting.  Set "
                      + "RISE_TRAJECTORY_DIR to record elsewhere.")

                // GUI stage 2: display-only verbosity, independent of
                // trajectory recording above (that logs to a file for
                // eval tooling; this controls what the live transcript
                // shows).
                Toggle("Detailed transcript (auto-expand thinking)",
                       isOn: $detailedTranscript)
                .toggleStyle(.checkbox)
                .font(.caption)
                .help("Show the model's reasoning expanded by default. "
                      + "Off (default): thinking is collapsed to a word "
                      + "count and tool results stay one line — click "
                      + "either to expand. Only affects rows appended "
                      + "after this changes.")
            }

            Divider()

            // Doc 92 S8: harness access -- the APP-LEVEL MCP endpoint a
            // local harness (Claude Code, Codex CLI, ...) reaches through
            // `rise mcp`.  Off by default.  Review: the harness PROPOSES
            // edits you approve in the Proposals section; it can never
            // commit.  The endpoint survives scene switches and auto-starts
            // at launch while this is not Off; Off is the revoke.  Loopback
            // only, with a per-launch token kept in a private (0600)
            // discovery file that `rise mcp` reads -- the token is never
            // shown here, logged, or put on a command line.  Doc 92 S9:
            // Full: the harness COMMITS edits (labelled undo steps, listed
            // under Harness activity); a one-time confirmation, then a
            // persistent pill in the top bar with one-click Revoke.
            VStack(alignment: .leading, spacing: 4) {
                Text("Harness access (MCP)")
                    .font(.caption2)
                    .foregroundColor(.secondary)
                Picker("Harness access", selection: Binding(
                    get: { chat.harnessAccess },
                    set: { chat.setHarnessAccess($0) }
                )) {
                    Text("Off").tag(RISEHarnessAccessMode.off)
                    Text("Review").tag(RISEHarnessAccessMode.review)
                    Text("Full").tag(RISEHarnessAccessMode.full)
                }
                .pickerStyle(.segmented)
                .labelsHidden()
                .font(.caption)
                .help("Review: a local MCP client (e.g. Claude Code) can read "
                      + "the open scene and PROPOSE edits you approve below. "
                      + "Full: it edits the scene directly; every edit is an "
                      + "undo step and is listed under Harness activity. "
                      + "Off stops the endpoint and disconnects every client.")
                .alert("Give a local harness full control?",
                       isPresented: Binding(
                           get: { chat.fullControlConfirmationPending },
                           set: { if !$0 { chat.cancelFullControlConfirmation() } })) {
                    Button("Allow Full Control") { chat.confirmFullControl() }
                    Button("Cancel", role: .cancel) { chat.cancelFullControlConfirmation() }
                } message: {
                    Text(ChatViewModel.fullControlConfirmationText)
                }

                if chat.harnessAccess == .full {
                    HarnessActivityList(chat: chat)
                }

                if let error = chat.harnessError {
                    Text(error)
                        .font(.caption2)
                        .foregroundColor(.orange)
                        .fixedSize(horizontal: false, vertical: true)
                }

                if chat.harnessAccess != .off && chat.harnessError == nil {
                    VStack(alignment: .leading, spacing: 3) {
                        Text("Listening on 127.0.0.1:\(chat.harnessPort). Connect once with:")
                            .font(.caption2)
                            .foregroundColor(.secondary)
                        if let command = chat.harnessConnectCommand {
                            HStack(spacing: 4) {
                                Text(command)
                                    .font(.system(.caption2, design: .monospaced))
                                    .textSelection(.enabled)
                                    .lineLimit(2)
                                    .truncationMode(.middle)
                                Button {
                                    Self.copyToPasteboard(command)
                                } label: {
                                    Image(systemName: "doc.on.doc")
                                }
                                .buttonStyle(.borderless)
                                .help("Copy the command. It works before or after "
                                      + "RISE opens and across scene switches.")
                            }
                        } else {
                            Text("This build has no embedded `rise` CLI; run "
                                 + "`rise mcp` from a RISE build instead.")
                                .font(.caption2)
                                .foregroundColor(.secondary)
                                .fixedSize(horizontal: false, vertical: true)
                        }
                    }
                    .padding(.leading, 2)
                }
            }

            Divider()

            // Developer: the Agent (JSON-RPC) panel is the raw-wire debug
            // surface against the LIVE controller (propose_patch etc. go
            // straight through agentHandleLine) — it predates and is now
            // superseded by this Chat panel for everyday use, but stays
            // available for wire-level debugging.  Off by default so it
            // doesn't confuse everyday users; the headless CLI agent
            // session is unaffected either way (separate process/session).
            VStack(alignment: .leading, spacing: 2) {
                Text("Developer")
                    .font(.caption2)
                    .foregroundColor(.secondary)
                Toggle("Show raw JSON-RPC panel", isOn: $viewModel.showAgentDebugPanel)
                    .toggleStyle(.checkbox)
                    .font(.caption)
                    .help("Reveal the Agent (JSON-RPC) debug panel — the raw wire "
                          + "surface against the live controller. Superseded by "
                          + "Chat for everyday use.")
            }
        }
        .padding(12)
        .frame(width: 300)
        .onAppear {
            draftProvider = chat.provider
            draftModelId = chat.storedModelId(for: chat.provider)
            draftKey = ""
            keySaveNotice = nil
        }
    }

    private func applySelection() {
        chat.applyProviderSelection(draftProvider, modelId: draftModelId)
    }

    /// Secure-MCP slice 5c: copy the URL / bearer token to the general
    /// pasteboard. NEVER logs the value — this is the ONE place either
    /// value should ever leave `ChatViewModel`'s published state besides
    /// the read-only Text views above it.
    private static func copyToPasteboard(_ value: String) {
        let pasteboard = NSPasteboard.general
        pasteboard.clearContents()
        pasteboard.setString(value, forType: .string)
    }
}


// MARK: - Doc 92 S9: Full control activity feed and pill

/// "Harness activity": the committed harness edits in the open scene,
/// newest first, polled at the proposals cadence while Full control is on.
struct HarnessActivityList: View {
    @ObservedObject var chat: ChatViewModel
    private let timer = Timer.publish(every: 0.5, on: .main, in: .common).autoconnect()

    var body: some View {
        VStack(alignment: .leading, spacing: 2) {
            Text("Harness activity")
                .font(.caption2)
                .foregroundColor(.secondary)
            if chat.harnessActivity.isEmpty {
                Text("No harness edits yet in this scene.")
                    .font(.caption2)
                    .foregroundColor(.secondary)
            } else {
                ForEach(chat.harnessActivity.reversed()) { e in
                    HStack(alignment: .firstTextBaseline, spacing: 4) {
                        Text(e.time, style: .time)
                            .font(.system(.caption2, design: .monospaced))
                            .foregroundColor(.secondary)
                        Text(e.label)
                            .font(.system(.caption2, design: .monospaced))
                        Text(e.verb)
                            .font(.caption2.weight(.semibold))
                        Text(e.summary)
                            .font(.caption2)
                            .lineLimit(1)
                            .truncationMode(.middle)
                    }
                    .help(e.undoLabel.isEmpty ? e.summary : "Undo label: \(e.undoLabel)")
                }
            }
        }
        .padding(.leading, 2)
        .onAppear { chat.refreshHarnessActivity() }
        .onReceive(timer) { _ in chat.refreshHarnessActivity() }
    }
}

/// Doc 94 root approval (follow-up, 2026-12-12; owner ruling "Harness
/// asks, I approve"): a connected harness asked to open or create a scene
/// in a folder outside the project root.  RISE never lets a harness pick
/// its own root (RISE runs outside the harness's sandbox), so the user
/// answers here, in the window, and only here.  An in-window banner, not
/// an app-modal alert: the rest of the window stays usable, and nothing
/// happens until the user clicks.  The request expires after 5 minutes;
/// Revoke clears it.
struct HarnessRootRequestBanner: View {
    @ObservedObject var chat: ChatViewModel

    /// Review follow-up 5: harness-supplied or on-disk text shown to the
    /// user with every control character and every bidirectional
    /// formatting character (which can make a path read as another)
    /// written out as `\u{XXXX}`, so what the user reads is what RISE uses.
    static func visible(_ text: String) -> String {
        var out = ""
        for scalar in text.unicodeScalars {
            let v = scalar.value
            let bidi = v == 0x061C || v == 0x200E || v == 0x200F || (0x202A...0x202E).contains(v)
                || (0x2066...0x2069).contains(v)
            if bidi || scalar.properties.generalCategory == .control || scalar.properties.generalCategory == .format {
                out += String(format: "\\u{%04X}", v)
            } else {
                out.unicodeScalars.append(scalar)
            }
        }
        return out
    }
    private let timer = Timer.publish(every: 1.0, on: .main, in: .common).autoconnect()

    var body: some View {
        Group {
            if let rq = chat.harnessRootRequest {
                HStack(alignment: .top, spacing: 12) {
                    Image(systemName: "folder.badge.questionmark")
                        .font(.system(size: 18))
                        .foregroundColor(.orange)
                    VStack(alignment: .leading, spacing: 4) {
                        Text("A connected harness asks to use a folder")
                            .font(.callout.weight(.semibold))
                        // The label is harness-supplied text: quoted, never styled as RISE's own words.
                        Text("\u{201C}\(Self.visible(rq.label))\u{201D} asked to \(rq.creates ? "create a scene" : "open a scene") here. "
                             + "If you allow it, this folder becomes the project root of every connected harness with "
                             + "Full control: RISE will open and create files and write in it for them until you Revoke, "
                             + "quit RISE, or open a scene yourself:")
                            .font(.callout)
                            .fixedSize(horizontal: false, vertical: true)
                        Text(Self.visible(rq.folder))
                            .font(.system(.callout, design: .monospaced))
                            .textSelection(.enabled)
                            .fixedSize(horizontal: false, vertical: true)
                    }
                    Spacer(minLength: 8)
                    Button("Deny") { chat.answerHarnessRootRequest(allow: false) }
                    Button("Allow") { chat.answerHarnessRootRequest(allow: true) }
                }
                .padding(.horizontal, 14)
                .padding(.vertical, 10)
                .background(Color.orange.opacity(0.12))
                .overlay(alignment: .bottom) {
                    Rectangle().fill(Color.orange.opacity(0.5)).frame(height: 1)
                }
            }
        }
        .onReceive(timer) { _ in
            if chat.harnessRootRequest != nil { chat.refreshHarnessRootRequest() }   // expiry, Revoke
        }
    }
}

/// The persistent Full-control indicator: "<client> · full control ·
/// Revoke".  Shown in the top bar whenever Full control is on, whatever
/// panel is open.  Revoke is Off (the real revoke).
struct HarnessFullControlPill: View {
    @ObservedObject var chat: ChatViewModel
    private let timer = Timer.publish(every: 0.5, on: .main, in: .common).autoconnect()

    var body: some View {
        if chat.harnessAccess == .full {
            HStack(spacing: 6) {
                Circle().fill(Color.orange).frame(width: 7, height: 7)
                Text("\(chat.harnessPillClientName) · full control")
                    .font(.caption.weight(.semibold))
                    .lineLimit(1)
                Button("Revoke") { chat.revokeHarnessAccess() }
                    .buttonStyle(.borderless)
                    .font(.caption.weight(.semibold))
                    .foregroundColor(.orange)
                    .help("Turn harness access Off now: no harness edit lands after this, "
                          + "and every connected client is disconnected.")
            }
            .padding(.horizontal, 9)
            .padding(.vertical, 4)
            .background(Capsule().fill(Color.orange.opacity(0.15)))
            .overlay(Capsule().stroke(Color.orange.opacity(0.6), lineWidth: 1))
            .help("A local harness has full control of this scene (Settings: Harness access).")
            .onReceive(timer) { _ in chat.refreshHarnessActivity() }
        }
    }
}

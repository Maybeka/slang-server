//------------------------------------------------------------------------------
// SlangLspClient.h
// LSP client implementation for Slang.
//
// SPDX-FileCopyrightText: Hudson River Trading
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#pragma once

#include "Config.h"
#include "lsp/LspClient.h"
#include "lsp/LspTypeExtensions.h"
#include <algorithm>
#include <optional>
#include <rfl/from_generic.hpp>
#include <rfl/to_generic.hpp>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

class SlangLspClient : public lsp::LspClient {
public:
    enum class InteractionSource {
        editor,
        codeLensSelect,
        codeLensGotoInstantiation,
        hierarchy,
        modules,
        terminal,
        waveform,
        waveformNetlist,
    };

    struct ActivateInstanceParams {
        std::string hierPath;
        InteractionSource interactionSource;
    };

    struct QuickPickItem {
        std::string label;
        std::optional<std::string> description;
        lsp::LSPAny value;
    };

    struct QuickPickParams {
        std::string placeholder;
        std::vector<QuickPickItem> items;
        /// The selected item's value is passed as this command's sole argument.
        std::string onSelectCommand;
        /// Clients with a hierarchy UI route the selection through that UI using this source.
        std::optional<InteractionSource> interactionSource;
    };

    struct Capabilities {
        /// Experimental slang-server inactive-regions extension.
        bool inactiveRegionsSupported = false;

        /// [`textDocument.definition.linkSupport`](https://microsoft.github.io/language-server-protocol/specifications/lsp/3.17/specification/#definitionClientCapabilities)
        bool definitionLinksSupported = false;

        /// [`textDocument.completion.completionItem.resolveSupport`](https://microsoft.github.io/language-server-protocol/specifications/lsp/3.17/specification/#completionClientCapabilities)
        bool completionEditResolveSupported = false;

        /// Client offered "utf-8" in `general.positionEncodings`. Otherwise columns use UTF-16.
        bool utf8Positions = false;

        Capabilities() = default;

        explicit Capabilities(const lsp::ClientCapabilities& capabilities) {
            const auto& textDocument = capabilities.textDocument;
            definitionLinksSupported = textDocument && textDocument->definition &&
                                       textDocument->definition->linkSupport.value_or(false);

            if (textDocument && textDocument->completion &&
                textDocument->completion->completionItem &&
                textDocument->completion->completionItem->resolveSupport) {
                const auto& properties =
                    textDocument->completion->completionItem->resolveSupport->properties;
                auto supports = [&](std::string_view property) {
                    return std::ranges::find(properties, property) != properties.end();
                };
                completionEditResolveSupported = supports("insertText") &&
                                                 supports("insertTextFormat") &&
                                                 supports("textEdit");
            }

            if (capabilities.general && capabilities.general->positionEncodings) {
                const auto& encs = *capabilities.general->positionEncodings;
                utf8Positions = std::ranges::find(encs, "utf-8") != encs.end();
            }

            if (!capabilities.experimental)
                return;

            auto experimental = rfl::from_generic<lsp::ExperimentalClientCapabilities>(
                *capabilities.experimental);
            inactiveRegionsSupported = experimental && experimental->inactiveRegions &&
                                       experimental->inactiveRegions->inactiveRegions.value_or(
                                           false);
        }
    } capabilities;

private:
    bool m_diagnosticPublicationReady = false;
    std::unordered_map<URI, lsp::PublishDiagnosticsParams> m_startupDiagnostics;
    std::unordered_map<URI, URI> m_editorIdentities;

    /// Pack arbitrary values into the LSP `arguments` array via rfl serialization.
    template<typename... Args>
    static std::vector<lsp::LSPAny> passArgs(Args&&... args) {
        return {rfl::to_generic(std::forward<Args>(args))...};
    }

public:
    struct EditorView {
        int version;
        // Only needed when separate editors can send incremental edits against
        // different versions of the same physical document.
        std::optional<std::string> text;
    };
    using EditorViews = std::unordered_map<URI, EditorView>;

    const URI& documentIdentity(const URI& uri) const {
        auto found = m_editorIdentities.find(uri);
        return found == m_editorIdentities.end() ? uri : found->second;
    }

    const URI& primaryEditor(const URI& physical, const URI& opened) const {
        auto found = m_primaryByPhysical.find(physical);
        return found == m_primaryByPhysical.end() ? opened : found->second;
    }

    EditorViews& openEditor(const URI& uri, const URI& physical, const URI& identity,
                            int version) {
        if (uri != identity)
            m_editorIdentities.insert_or_assign(uri, identity);
        m_primaryByPhysical.try_emplace(physical, identity);
        auto& views = m_editorDocuments.try_emplace(identity, EditorDocument{physical, {}})
                          .first->second.views;
        views.insert_or_assign(uri, EditorView{.version = version, .text = std::nullopt});
        return views;
    }

    EditorViews* editorViews(const URI& identity) {
        auto found = m_editorDocuments.find(identity);
        return found == m_editorDocuments.end() ? nullptr : &found->second.views;
    }

    bool closeEditor(const URI& uri, const URI& identity) {
        m_editorIdentities.erase(uri);
        auto found = m_editorDocuments.find(identity);
        if (found == m_editorDocuments.end())
            return false;
        auto& document = found->second;
        document.views.erase(uri);
        if (uri != document.physical || !document.views.empty())
            publishEditorDiagnostics({.uri = uri, .version = std::nullopt, .diagnostics = {}});
        if (!document.views.empty())
            return true;
        m_primaryByPhysical.erase(document.physical);
        m_editorDocuments.erase(found);
        return false;
    }

    void publishEditorDiagnostics(const lsp::PublishDiagnosticsParams& params) {
        if (m_diagnosticPublicationReady)
            lsp::LspClient::onDocPublishDiagnostics(params);
        else
            m_startupDiagnostics.insert_or_assign(params.uri, params);
    }

    void onDocPublishDiagnostics(const lsp::PublishDiagnosticsParams& params) override {
        auto* views = editorViews(params.uri);
        if (!views) {
            publishEditorDiagnostics(params);
            return;
        }
        for (const auto& [uri, view] : *views) {
            if (uri == params.uri && view.version == params.version)
                publishEditorDiagnostics(params);
            else
                publishEditorDiagnostics(
                    {.uri = uri, .version = view.version, .diagnostics = params.diagnostics});
        }
    }

    void finishDiagnosticStartup() {
        m_diagnosticPublicationReady = true;
        for (const auto& [_, params] : m_startupDiagnostics)
            lsp::LspClient::onDocPublishDiagnostics(params);
        m_startupDiagnostics.clear();
    }

    void onTextDocumentInactiveRegions(const lsp::InactiveRegionsParams& params) override {
        if (auto* views = editorViews(params.uri)) {
            for (const auto& [uri, _] : *views)
                lsp::LspClient::onTextDocumentInactiveRegions({.uri = uri, .regions = params.regions});
        }
        else {
            lsp::LspClient::onTextDocumentInactiveRegions(params);
        }
    }

private:
    struct EditorDocument {
        URI physical;
        EditorViews views;
    };
    std::unordered_map<URI, URI> m_primaryByPhysical;
    std::unordered_map<URI, EditorDocument> m_editorDocuments;

public:

    virtual void setConfig(const Config& params) {
        lsp::sendNotification("slang/setConfig", rfl::to_generic(params));
    }

    std::monostate getClientUnregisterCapability(const lsp::UnregistrationParams& params) override {
        lsp::sendRequest("client/unregisterCapability",
                         rfl::to_generic<rfl::UnderlyingEnums>(params));
        return std::monostate{};
    }

    std::monostate getClientRegisterCapability(const lsp::RegistrationParams& params) override {
        lsp::sendRequest("client/registerCapability",
                         rfl::to_generic<rfl::UnderlyingEnums>(params));
        return std::monostate{};
    }

    virtual void onActiveInstanceChanged(const ActivateInstanceParams& params) {
        lsp::sendNotification("slang/activeInstanceChanged", rfl::to_generic(params));
    }

    lsp::Command makeActivateInstanceCommand(std::string title, std::string tooltip,
                                             std::string_view instance,
                                             InteractionSource source) const {
        return lsp::Command{
            .title = std::move(title),
            .tooltip = std::move(tooltip),
            .command = "slang.activateInstance",
            .arguments = std::vector<lsp::LSPAny>{rfl::to_generic<rfl::UnderlyingEnums>(
                ActivateInstanceParams{.hierPath = std::string(instance),
                                       .interactionSource = source})},
        };
    }

    lsp::Command makeQuickPickCommand(std::string title, std::string tooltip,
                                      std::string placeholder, std::string_view activeValue,
                                      const std::vector<std::string>& values,
                                      std::string onSelectCommand,
                                      std::optional<InteractionSource> interactionSource) const {
        std::vector<QuickPickItem> items;
        items.reserve(values.size());
        for (const auto& value : values) {
            items.push_back(QuickPickItem{
                .label = value,
                .description = value == activeValue ? std::optional<std::string>("(current)")
                                                    : std::nullopt,
                .value = interactionSource
                             ? rfl::to_generic<rfl::UnderlyingEnums>(ActivateInstanceParams{
                                   .hierPath = value,
                                   .interactionSource = *interactionSource,
                               })
                             : rfl::to_generic(value),
            });
        }
        return lsp::Command{
            .title = std::move(title),
            .tooltip = std::move(tooltip),
            .command = "slang.quickPick",
            .arguments = passArgs(QuickPickParams{
                .placeholder = std::move(placeholder),
                .items = std::move(items),
                .onSelectCommand = std::move(onSelectCommand),
                .interactionSource = interactionSource,
            }),
        };
    }
};

/**
 * @file ui_system.h
 * @brief Headless RmlUi layout & rendering backend completely encapsulated behind pImpl.
 *
 * ZERO RmlUi headers are included here so EnTT/ECS/engine/test translation
 * units stay completely decoupled from RmlUi internals.
 *
 * Data flow:
 *  - Consumes canonical SkollaInputEvent records (keyboard, mouse move/button/scroll,
 *    multi-touch, viewport size, and SKOLLA_INPUT_TEXT UTF-32 codepoints) and
 *    annotates each with SkollaInputUIFlags; nothing is filtered out.
 *  - Evaluates HTML/CSS (RML/RCSS) layout and emits flat screen-space
 *    SkollaUIVertex (20 B), uint32_t indices, and coalesced SkollaUIDrawCommand (28 B)
 *    batches directly into SnapshotManager::FrameBuffer.
 *  - Uses an embedded zero-dependency bitmap FontEngineInterface so text layout,
 *    measurement, wrapping, text input, and atlas-mapped glyph quads work
 *    identically across desktop, Android, iOS, and WebGL.
 */

#ifndef SKOLLA_ENGINE_UI_UI_SYSTEM_H
#define SKOLLA_ENGINE_UI_UI_SYSTEM_H

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "skolla_engine/skolla_engine_c_api.h"
#include "skolla_engine/skolla_input_event.h"
#include "wasm/wasm_abi.h"

namespace skolla::ui {

/** @brief CPU-side copy of an RmlUi-generated texture (e.g. glyph atlas). */
struct UiTextureData {
    uint32_t             width = 0;
    uint32_t             height = 0;
    std::vector<uint8_t> rgba_premultiplied; /**< 4 bytes per pixel (R, G, B, A premultiplied). */
};

/** @brief Diagnostic counters exposed by UiSystem. */
struct UiStats {
    uint32_t document_count = 0;
    uint32_t last_vertex_count = 0;
    uint32_t last_index_count = 0;
    uint32_t last_command_count = 0;
    uint32_t generated_texture_count = 0;
    uint64_t events_processed = 0;
    bool     mouse_interacting = false;
};

/** @brief Callback invoked when a bound RmlUi DOM event fires (e.g. "click", "submit"). */
using UiEventCallback =
    std::function<void(const std::string& event_type, const std::string& element_id)>;

/**
 * @brief Hooks bridging UI textures to the durable command channel. A texture is
 *        announced when first drawn (never for a document that was only loaded).
 */
struct UiHostCallbacks {
    std::function<void(uint32_t asset_id, std::string_view uri)> register_asset;
    std::function<void(uint32_t asset_id)> unregister_asset;
    std::function<void(uint32_t texture_id, uint32_t width, uint32_t height, const uint8_t* rgba)>
        create_texture;
    std::function<void(uint32_t texture_id)> release_texture;
};

/** @brief Opaque handle to a loaded document. */
using UiDocumentHandle = void*;

/**
 * @brief Owns a per-engine RmlUi Context, custom RenderInterface, and DOM bindings.
 *
 * @note Thread-safety: all methods run on the simulation/authoring thread for a
 *       given SkollaEngine instance. Global RmlUi initialization, shutdown, and
 *       internal singleton state are reference-counted and mutex-guarded across
 *       concurrent SkollaEngine instances.
 */
class UiSystem {
public:
    explicit UiSystem(int32_t width = 1280, int32_t height = 720, float dp_ratio = 1.0f);
    ~UiSystem();

    UiSystem(const UiSystem&) = delete;
    UiSystem& operator=(const UiSystem&) = delete;

    /** @brief Resizes the virtual UI viewport (pixels, top-left origin) and dp ratio. */
    void set_viewport(int32_t width, int32_t height, float dp_ratio = 1.0f);

    /** @brief Reads the active virtual UI viewport dimensions and dp ratio. */
    void get_viewport(int32_t& width, int32_t& height, float& dp_ratio) const noexcept;

    /** @brief Connects UI textures to the host; empty callbacks silence them. */
    void set_host_callbacks(UiHostCallbacks callbacks);

    /** @brief Image URIs below `directory` are reported to the host relative to it. */
    void set_base_directory(const std::string& directory);

    /**
     * @brief Pre-registers dimensions and host asset ID for an external UI texture URI
     *        so RmlUi can lay out <img>/decorator quads without touching disk.
     */
    void register_texture_metadata(const std::string& uri, uint32_t asset_id,
                                   int32_t width, int32_t height);

    /** @brief Registers a font face name/file with the headless font engine. */
    bool load_font_face(const std::string& path, bool fallback = false);

    /** @brief Loads and optionally shows an .rml document from disk. */
    bool load_document_file(const std::string& path, bool show = true);

    /** @brief Loads and optionally shows an RML document from an in-memory UTF-8 string. */
    bool load_document_rml(const std::string& rml,
                           const std::string& source_url = "[memory]",
                           bool show = true);

    /** @brief Loads a document without showing it; null on failure. */
    [[nodiscard]] UiDocumentHandle open_document_file(const std::string& path);

    /** @brief Shows a document returned by open_document_file(). */
    void show_document(UiDocumentHandle document);

    /** @brief Unloads one document (and any bindings inside it). */
    void close_document(UiDocumentHandle document);

    /** @brief Unloads all loaded documents in this context. */
    void unload_all_documents();

    /** @brief Sets inner RML/text of the first element matching `element_id` across loaded docs. */
    bool set_element_text(const std::string& element_id, const std::string& rml_or_text);

    /** @brief Reads inner RML/text of the first element matching `element_id` (empty if missing). */
    [[nodiscard]] std::string get_element_text(const std::string& element_id) const;

    /** @brief Reads the current value of an <input> or <textarea> element matching `element_id`. */
    [[nodiscard]] std::string get_input_value(const std::string& element_id) const;

    /** @brief Sets the value of an <input> / <textarea> / <select> element matching `element_id`. */
    bool set_input_value(const std::string& element_id, const std::string& value);

    /** @brief Sets an inline RCSS property on the first element matching `element_id`. */
    bool set_element_property(const std::string& element_id,
                              const std::string& property,
                              const std::string& value);

    /** @brief Adds or removes a CSS class on the first element matching `element_id`. */
    bool set_element_class(const std::string& element_id, const std::string& class_name,
                           bool active);

    /**
     * @brief Focuses the element matching `element_id` (enabling keyboard/gamepad menu nav).
     *        It is highlighted (`:focus-visible`) only if the last input was a
     *        gamepad's; otherwise the first gamepad or Enter/Space/Tab press shows it.
     */
    bool focus_element(const std::string& element_id);

    /** @brief Releases UI focus back to gameplay (matching clicking outside the UI). */
    void blur_focus();

    /** @brief Drains accumulated bubbling click/change/submit DOM events for WASM systems. */
    void drain_wasm_events(std::vector<SkollaWasmUiEvent>& out);

    /** @brief Reads scrollLeft / scrollTop of an element matching `element_id`. */
    bool get_element_scroll(const std::string& element_id,
                            float& out_scroll_left, float& out_scroll_top) const;

    /** @brief Registers the callback invoked when any bound element event fires. */
    void set_event_callback(UiEventCallback cb);

    /** @brief Binds an RmlUi event (e.g. "click", "change", "submit", "keydown") on `element_id`. */
    bool bind_event(const std::string& element_id, const std::string& event_type);

    /**
     * @brief Translates and dispatches a frame's canonical SkollaInputEvent batch into RmlUi
     *        (keyboard, mouse move/button/scroll, touch, gamepad navigation, viewport,
     *        and SKOLLA_INPUT_TEXT) and sets each event's ui_flags.
     */
    void process_inputs(std::vector<SkollaInputEvent>& events);

    /** @brief Releases every held key, button and finger without triggering clicks
     *         (used after input events were lost). */
    void release_all_inputs();

    /** @brief Id of the element with focus (empty if none or it has no id). */
    [[nodiscard]] std::string focused_element_id() const;

    /** @brief Current SkollaUIStateFlags, refreshed by process_inputs/update_and_render. */
    [[nodiscard]] uint32_t input_state() const noexcept;

    /**
     * @brief Advances RmlUi deterministic clock, runs layout/animations, and writes
     *        screen-space UI geometry directly into the snapshot frame buffer vectors.
     */
    void update_and_render(float delta_time,
                           std::vector<SkollaUIVertex>& out_vertices,
                           std::vector<uint32_t>& out_indices,
                           std::vector<SkollaUIDrawCommand>& out_commands);

    /** @brief Retrieves RGBA premultiplied pixel data of a generated texture (e.g. font atlas). */
    [[nodiscard]] bool get_generated_texture(uint32_t texture_id, UiTextureData& out) const;

    /** @brief Returns UI diagnostic counters. */
    [[nodiscard]] UiStats stats() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace skolla::ui

#endif /* SKOLLA_ENGINE_UI_UI_SYSTEM_H */

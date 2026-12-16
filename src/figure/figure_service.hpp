#pragma once

#include <numkit/bundle/standard_engine.hpp>
#include <numkit/ide/ide_protocol.hpp>

namespace numkit::ide {

/// Returns the current monotonic `GraphicsScene` generation for `engine`.
[[nodiscard]] keel::u64 currentSceneGeneration(const StandardEngine& engine) noexcept;

/// Enumerates all live Figure nodes in `engine`'s `GraphicsScene` for `FigureListResp` push/pull synchronization.
[[nodiscard]] FigureListResponse buildFigureListResponse(const StandardEngine& engine);

/// Projects a `Figure` subtree with viewport-aware M4 / 2D spatial / grid LOD decimation.
[[nodiscard]] FigureViewResponse buildFigureViewResponse(
    StandardEngine& engine,
    const FigureViewRequest& req
);

/// Finds the exact nearest sample in full-resolution `GraphicsScene` data for interactive Data Tips.
[[nodiscard]] FigureHitTestResponse handleFigureHitTest(
    StandardEngine& engine,
    const FigureHitTestRequest& req
);

/// Applies interactive UI actions (zoom/pan limits, reset view, 3D orbit, grid/legend/colorbar/series toggles, colormap, clf, close) back to `GraphicsScene`.
[[nodiscard]] FigureInteractResponse handleFigureInteract(
    StandardEngine& engine,
    const FigureInteractRequest& req
);

/// Exports a figure to PNG / SVG / PDF / EPS / raw RGBA bytes and/or writes directly to disk.
[[nodiscard]] FigureExportResponse handleFigureExport(
    StandardEngine& engine,
    const FigureExportRequest& req
);

} // namespace numkit::ide

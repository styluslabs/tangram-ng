#pragma once

#include "data/tileSource.h"
#include "gl/texture.h"
#include "tile/tileTask.h"
#include "tile/tileHash.h"
#include "util/mapProjection.h"

#include <functional>
#include <map>
#include <mutex>

namespace Tangram {

class RasterSource : public TileSource {

    using Cache = std::map<TileID, std::weak_ptr<Texture>>;
    std::shared_ptr<Cache> m_textures;

    TextureOptions m_texOptions;

    std::shared_ptr<Texture> m_emptyTexture;

    friend class TileTask;
    friend class TileSource;
    friend class FrameInfo;
protected:
    std::shared_ptr<TileData> m_tileData;

    std::shared_ptr<TileData> parse(const DataTask& _task) const override;

    // decoded texture is removed from cache when deleted
    std::shared_ptr<Texture> createTexture(TileID _tile, const std::vector<char>& _rawTileData);

    // add texture to cache (main thread), returning cached texture if already present
    std::shared_ptr<Texture> cacheTexture(const TileID& _tileId, std::shared_ptr<Texture> _texture);

    // decode texture of _task if not done yet (worker thread)
    void decode(DataTask& _task);

public:

    bool m_keepTextureData = false;
    // smooth float (DEM) textures bilinearly upsampled from coarser grid (source option smooth_upsampled)
    bool m_smoothUpsampled = false;

    RasterSource(const std::string& _name, std::unique_ptr<DataSource> _sources,
                 TextureOptions _options, TileSource::ZoomOptions _zoomOptions = {});

    // TODO Is this always PNG or can it also be JPEG?
    const char* mimeType() const override { return "image/png"; };

    std::shared_ptr<Texture> getTexture(TileID _tile);

    // number of live cached textures and their memory: GPU size plus heap copy if retained (main thread)
    size_t cacheMemoryUsage(size_t* _count = nullptr) const;

    // raster tile used for subtask of tile _tile from source _src
    TileID subTaskTileID(const TileSource& _src, TileID _tile) const;

    Raster getRaster(ProjectedMeters _meters);

    std::shared_ptr<DataTask> getDataTask(TileID _tile) override;

    bool isRaster() const override { return true; }

    void generateGeometry(bool _generateGeometry) override;

    std::shared_ptr<Texture> emptyTexture() { return m_emptyTexture; }

};

}

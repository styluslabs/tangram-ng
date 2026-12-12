#include "labels/labelManager.h"

#include "data/tileSource.h"
#include "gl/primitives.h"
#include "gl/shaderProgram.h"
#include "labels/curvedLabel.h"
#include "labels/labelSet.h"
#include "labels/obbBuffer.h"
#include "labels/textLabel.h"
#include "map.h"
#include "marker/marker.h"
#include "platform.h"
#include "scene/scene.h"
#include "style/pointStyle.h"
#include "style/style.h"
#include "style/textStyle.h"
#include "tile/tile.h"
#include "tile/tileCache.h"
#include "tile/tileManager.h"
#include "view/view.h"
#include "util/elevationManager.h"

#include "util/glm.h"

#include <cassert>

namespace Tangram {

LabelManager::LabelManager()
    : m_needUpdate(false),
      m_lastZoom(0.0f) {}

LabelManager::~LabelManager() {}

void LabelManager::processLabelUpdate(const ViewState& _viewState, const LabelSet* _labelSet, Style* _style,
                                const Tile* _tile, const Marker* _marker, ElevationManager* _elevManager,
                                float _dt, bool _onlyRender) {

    assert(_tile || _marker);
    // TODO appropriate buffer to filter out-of-screen labels
    float border = 256.0f;
    AABB extendedBounds(-border, -border,
                        _viewState.viewportSize.x + border,
                        _viewState.viewportSize.y + border);

    AABB screenBounds(0, 0,
                      _viewState.viewportSize.x,
                      _viewState.viewportSize.y);

    bool drawAllLabels = Tangram::getDebugFlag(DebugFlags::draw_all_labels);

    // use blendOrder == INT_MAX to indicate debug style
    glm::mat4 elevMVP;
    bool recalcPos = false, behindCam = false;
    bool useElev = _elevManager && _style->blendOrder() < INT_MAX;
    bool setElev = useElev && (_marker || _elevManager->hasTile(_tile->getID()));
    if (useElev) {
        if (_tile) {
            _elevManager->setMinZoom(!_tile->rasters().empty() ?
                                     _tile->rasters().back().tileID.z : std::min(int(_tile->getID().z), 14));
        }
        // if depth data is older than last frame, we have to recalculate label positions
        auto& depthData = _elevManager->getDepthData();
        if (depthData.viewPos != m_lastViewPos || depthData.viewProj != m_lastViewProj) {
            glm::mat4 modelMat = _tile ? _tile->getModelMatrix() : _marker->modelMatrix();
            glm::dvec2 origin = _tile ? _tile->getOrigin() : _marker->origin();
            double offset = _tile ? _tile->getScale()/2 : 0;
            auto relorigin = MapProjection::wrapProjectedMeters((origin + offset) - depthData.viewPos) - offset;
            modelMat[3][0] = float(relorigin.x);
            modelMat[3][1] = float(relorigin.y);
            elevMVP = glm::matmul(depthData.viewProj, modelMat);
            recalcPos = true;
        }
    }

    for (auto& label : _labelSet->getLabels()) {
        if (!drawAllLabels && (label->state() == Label::State::dead) ) {
            continue;
        }

        if (setElev && !label->m_elevationSet) {
            if (_tile) {
                label->m_elevationSet = label->setElevation(*_elevManager, _tile->getOrigin(), _tile->getScale());
            } else if (_marker) {
                double scale = _marker->extent();  // see Marker::setMesh()
                if (scale <= 0) { scale = MapProjection::metersPerTileAtZoom(_marker->builtZoomLevel()); }
                label->m_elevationSet = label->setElevation(*_elevManager, _marker->origin(), scale);
            }
        }

        // terrain depth is from previous frame, so we must compare label position before Label::update()
        glm::vec4 screenCoord = label->screenCoord();   //glm::vec4(0);
        if (recalcPos) {
            auto worldPos = glm::vec4(label->modelCenter(), 1.f);
            screenCoord = worldToScreenSpace(elevMVP, worldPos, _viewState.viewportSize, behindCam);
        }

        Range transformRange;
        ScreenTransform transform { m_transforms, transformRange };

        // Use extendedBounds when labels take part in collision detection.
        auto bounds = (_onlyRender || !label->canOcclude()) ? screenBounds : extendedBounds;

        const glm::mat4& mvp = _tile ? _tile->mvp() : _marker->modelViewProjectionMatrix();
        if (!label->update(mvp, _viewState, &bounds, transform)) {
            continue;
        }

        if (useElev) {
            // clamp to viewport to get reasonable behavior for labels entering and leaving screen
            glm::vec2 xyclamped = glm::clamp(glm::vec2(screenCoord), glm::vec2(0.f), screenBounds.max - 1.0f);
            float labelz = 1/screenCoord.w;
            float zdn = _elevManager->getDepth({xyclamped.x, xyclamped.y+2});
            float zup = _elevManager->getDepth({xyclamped.x, xyclamped.y-2});

            // need some hysteresis to reduce label flashing; hysteresis on thresh does not work well
            bool wasBehind = label->state() == Label::State::out_of_screen;
            float terrainz = wasBehind ? zdn : zup;
            float thresh = std::max(200.f, 0.002f*zup);  //std::max(200.0f, std::abs(zup - z00)) * (wasBehind ? 1 : 2);

            if (terrainz != 0 && screenCoord.w != 0 && labelz > terrainz + thresh) {
                label->enterState(Label::State::out_of_screen);
                continue;
            } else if (wasBehind) {
                label->enterState(Label::State::sleep);
            }
            //isBehindTerrain = coord.z > terrainz + 0.005f;  -- 0.005 NDC ~ 1000 - 1500m
            //LOGW("'%s' - Camera: label %f, terrain %f; delta: %f", label->debugTag.c_str(), labelz, terrainz, labelz - terrainz);
        }

        bool isProxy = _tile && _tile->isProxy();
        if (_onlyRender) {
            if (label->occludedLastFrame()) { label->occlude(); }

            if (label->visibleState() || !label->canOcclude()) {
                m_needUpdate |= label->evalState(_dt);
                label->addVerticesToMesh(transform, _viewState.viewportSize);
            }
        } else if (label->canOcclude()) {
            m_labels.emplace_back(label.get(), _style, _tile, _marker, isProxy, transformRange);
        } else {
            m_needUpdate |= label->evalState(_dt);
            label->addVerticesToMesh(transform, _viewState.viewportSize);
        }
        if (label->selectionColor()) {
            m_selectionLabels.emplace_back(label.get(), _style, _tile, _marker, isProxy, transformRange);
        }
    }

    if (useElev && _tile) { _elevManager->setMinZoom(0); }
}

std::pair<Label*, const Tile*> LabelManager::getLabel(uint32_t _selectionColor) const {

    for (auto& entry : m_selectionLabels) {

        if (entry.label->visibleState() &&
            entry.label->selectionColor() == _selectionColor) {

            return { entry.label, entry.tile };
        }
    }
    return {nullptr, nullptr};
}

static Style* getStyleById(const Scene& _scene, uint32_t id) {
    for (const auto& style : _scene.styles()) {
        if (style->getID() == id) { return style.get(); }
    }
    return nullptr;
}

void LabelManager::updateLabels(const ViewState& _viewState, float _dt, const Scene& _scene,
                          const std::vector<std::shared_ptr<Tile>>& _tiles,
                          const std::vector<std::unique_ptr<Marker>>& _markers,
                          bool _onlyRender) {

    if (!_onlyRender) { m_labels.clear(); }

    m_selectionLabels.clear();

    m_needUpdate = false;

    auto* elevManager = _scene.elevationManager();
    const auto& _styles = _scene.styles();
    for (const auto& tile : _tiles) {
        for (const auto& style : _styles) {
            const auto& mesh = tile->getMesh(*style);
            auto labels = mesh ? mesh->asLabelSet() : nullptr;
            if (!labels) { continue; }

            processLabelUpdate(_viewState, labels, style.get(), tile.get(), nullptr,
                               elevManager, _dt, _onlyRender);
        }
    }

    // Marker::builtZoomLevel() does not account for 3D LOD; more correct approach would be to figure out
    //  which tile each marker sits on (needs one pass over _tiles per marker)
    if (elevManager && !_tiles.empty()) {
        elevManager->setMinZoom(std::min(int(_tiles.back()->getID().z), 14));
    }

    for (const auto& marker : _markers) {

        if (!marker->isVisible() || !marker->mesh()) { continue; }

        if (marker->isAltMarker) {
            if (!_onlyRender) { marker->altMeshAdded = false; }
            if (!marker->altMeshAdded) { continue; }
        }

        Style* style = getStyleById(_scene, marker->styleId());
        const auto& mesh = marker->mesh();
        auto labels = mesh ? mesh->asLabelSet() : nullptr;
        if (!style || !labels) { continue; }

        processLabelUpdate(_viewState, labels, style, nullptr, marker.get(),
                           elevManager, _dt, _onlyRender);
    }

    if (elevManager) { elevManager->setMinZoom(0); }
#if 0  //def DEBUG
    if (_scene.elevationManager()) {
        auto& depthData = _scene.elevationManager()->getDepthData();
        if (depthData.viewPos != m_lastViewPos || depthData.viewProj != m_lastViewProj) {
            LOGD("updateLabels frame %d: terrain depth data stale", Scene::frameCount);
        }
    }
#endif
}

void LabelManager::skipTransitions(const std::vector<const Style*>& _styles, Tile& _tile, Tile& _proxy) const {

    for (const auto& style : _styles) {

        const auto& tileMesh0 = _tile.getMesh(*style);
        auto* mesh0 = tileMesh0 ? tileMesh0->asLabelSet() : nullptr;
        if (!mesh0) { continue; }

        const auto& tileMesh1 = _proxy.getMesh(*style);
        auto* mesh1 = tileMesh1 ? tileMesh1->asLabelSet() : nullptr;
        if (!mesh1) { continue; }

        for (auto& l0 : mesh0->getLabels()) {
            if (!l0->canOcclude()) { continue; }
            if (l0->state() != Label::State::none) { continue; }

            for (auto& l1 : mesh1->getLabels()) {
                if (!l1->visibleState()) { continue; }
                if (!l1->canOcclude()) { continue;}

                // Using repeat group to also handle labels with dynamic style properties
                if (l0->options().repeatGroup != l1->options().repeatGroup) { continue; }
                // if (l0->hash() != l1->hash()) { continue; }

                float d2 = glm::distance2(l0->screenCenter(), l1->screenCenter());

                // The new label lies within the circle defined by the bbox of l0
                if (sqrt(d2) < std::max(l0->dimension().x, l0->dimension().y)) {
                    l0->skipTransitions();
                }
            }
        }
    }
}

std::shared_ptr<Tile> findProxy(int32_t _sourceID, const TileID& _proxyID,
                                const std::vector<std::shared_ptr<Tile>>& _tiles,
                                TileCache& _cache) {

    auto proxy = _cache.contains(_sourceID, _proxyID);
    if (proxy) { return proxy; }

    for (auto& tile : _tiles) {
        if (tile->getID() == _proxyID && tile->sourceID() == _sourceID) {
            return tile;
        }
    }
    return nullptr;
}

void LabelManager::skipTransitions(const Scene& _scene, const std::vector<std::shared_ptr<Tile>>& _tiles,
                                   TileManager& _tileManager, float _currentZoom) const {

    std::vector<const Style*> styles;

    for (const auto& style : _scene.styles()) {
        if (style->type() == StyleType::text || style->type() == StyleType::point) {
            styles.push_back(style.get());
        }
    }

    for (const auto& tile : _tiles) {
        TileID tileID = tile->getID();
        std::shared_ptr<Tile> proxy;

        // TileManager has all geometry (e.g. labels) generating sources
        auto source = _tileManager.getTileSource(tile->sourceID());
        if (!source) { assert(source); continue; }  // should never happen

        if (m_lastZoom < _currentZoom) {
            // zooming in, add the one cached parent tile
            proxy = findProxy(tile->sourceID(), tileID.getParent(source->zoomBias()), _tiles,
                              *_tileManager.getTileCache());
            if (proxy) { skipTransitions(styles, *tile, *proxy); }
        } else {
            // zooming out, add the 4 cached children tiles
            for (int i = 0; i < 4; i++) {
                proxy = findProxy(tile->sourceID(), tileID.getChild(i, source->maxZoom()), _tiles,
                                  *_tileManager.getTileCache());
                if (proxy) { skipTransitions(styles, *tile, *proxy); }
            }
        }
    }
}

// stable_labels debug flag (experimental): incumbency. Labels that existed but are hidden sort after all labels
//  shown last frame and all new labels, so a label hidden at t can't come back and displace a shown one (cascades
//  of flips: a higher priority label freed by another one's vanishing), and labels coming into view when panning
//  don't hide existing ones. Tile rebuilds at integer
//  zoom create new labels, which resets this, so history is bounded to one zoom level.
// hidden: asleep or fading out (labels occluded in a frame always leave visible/fading_in in that frame), incl.
//  labels coming into view (Label::update() puts labels outside the extended screen bounds to sleep); not new
//  (none, or out_of_screen: behind 3D terrain), shown or matched to a visible label of the previous tile
//  (skip_transition), or dead (not sorted); children use their parent's status so they stay after it
//  (handleOcclusions() needs parent first)
static bool hiddenOld(const Label* l) {
    if (l->isChild()) { l = l->relative(); }
    return l->state() & (Label::State::sleep | Label::State::fading_out);
}

bool LabelManager::priorityComparator(const LabelEntry& _a, const LabelEntry& _b) {
    if (_a.proxy != _b.proxy) {
        return _b.proxy;  // non-proxy over proxy
    }
    // integer part of priority defines groups; fractional part only orders labels within a group (below)
    float aprio = std::floor(_a.priority);
    float bprio = std::floor(_b.priority);
    if (_a.hiddenOld != _b.hiddenOld) {
        return _b.hiddenOld;  // zoom-in incumbency (stable_labels debug flag): hidden old labels last
    }
    if (aprio != bprio) {
        return aprio < bprio;
    }
    if (_a.tile && _b.tile) {
        if (_a.tile->getID().z != _b.tile->getID().z) {
            return _a.tile->getID().z > _b.tile->getID().z;  // higher zoom over lower zoom
        }
    } else if (_a.tile || _b.tile) {
        return (bool)_a.tile;  // tile labels over marker labels (maybe reverse this?)
    }

    auto l1 = _a.label;
    auto l2 = _b.label;

    // give priority to labels closer to camera
    float z1 = l1->screenCoord().z, z2 = l2->screenCoord().z;
    if (z1 != z2) {
        return z1 < z2;
    }

    // for tile labels, we want fractional priority over history
    if (_a.tile) {
      if (_a.priority != _b.priority) { return _a.priority < _b.priority; }  // already know int parts equal
      if (l1->isChild() != l2->isChild()) { return l2->isChild(); }  // non-child over child
    }

    // Note: This causes non-deterministic placement, i.e. depending on
    // navigation history.
    if (l1->occludedLastFrame() != l2->occludedLastFrame()) {
        return l2->occludedLastFrame();  // non-occluded over occluded
    }

    // marker labels can be very dense since they are not prefiltered by LabelCollider, so to avoid flashing
    //  we want history over fractional priority
    if (!_a.tile) {
        if (_a.priority != _b.priority) { return _a.priority < _b.priority; }  // already know int parts equal
        if (l1->isChild() != l2->isChild()) { return l2->isChild(); }  // non-child over child
    }

    // This prefers labels within screen over out_of_screen. Important for repeat groups!
    // Must be after sort on child because parent could be out of screen when child is not
    if (l1->visibleState() != l2->visibleState()) {
        return l1->visibleState();
    }

    if (l1->options().repeatGroup != l2->options().repeatGroup) {
        return l1->options().repeatGroup < l2->options().repeatGroup;
    }

    if (l1->type() == l2->type()) {
        return l1->candidatePriority() < l2->candidatePriority();
    }

    if (l1->hash() != l2->hash()) {
        return l1->hash() < l2->hash();
    }

    // exact tie: updateLabelSet() uses stable_sort, so ties keep the order updateLabels() added them in (the
    //  same in every run, unlike the memory addresses compared before)
    return false;
}

bool LabelManager::zOrderComparator(const LabelEntry& _a, const LabelEntry& _b) {

    if (_a.style != _b.style) {
        return _a.style->getID() < _b.style->getID();
    }

    if (_a.marker && _b.marker) {
        if (_a.marker->drawOrder() != _b.marker->drawOrder()) {
            return _a.marker->drawOrder() < _b.marker->drawOrder();
        }
    }

    // Sort by texture to reduce draw calls (increase batching)
    // (only grouping matters for batching; compare serials, not pointers, for a fixed order between textures)
    const Texture* ta = _a.label->texture();
    const Texture* tb = _b.label->texture();
    if (ta != tb) {
        return (ta ? ta->serial() : 0) < (tb ? tb->serial() : 0);
    }

    // Sort Markers by id
    if (_a.marker && _b.marker) {
        return _a.marker->id() < _b.marker->id();
    }

    // Add tile labels before markers; tile labels otherwise tie (stable_sort keeps their priority order)
    return _a.tile && !_b.tile;
}

void LabelManager::handleOcclusions(const ViewState& _viewState, bool _hideExtraLabels) {

    m_isect2d.clear();
    m_repeatGroups.clear();

    m_vacated.clear();
    if (m_stableLabels) {
        std::vector<OBB> vobbs;
        for (auto& entry : m_labels) {
            if (entry.label->m_vacatedZoom < 0) { continue; }
            Range range;
            OBBBuffer buf { vobbs, range };
            ScreenTransform transform { m_transforms, entry.transformRange };
            entry.label->obbs(transform, buf);
            for (auto& obb : buf) { m_vacated.emplace_back(entry.label, obb); }
        }
    }

    for (auto it = m_labels.begin(); it != m_labels.end(); ++it) {
        auto& entry = *it;
        auto* l = entry.label;

        // note that bounds needed even if label is occluded by repeat group (for example) to determine if
        //  label is on screen - could still be drawn if fading out
        ScreenTransform transform { m_transforms, entry.transformRange };
        OBBBuffer obbs { m_obbs, entry.obbsRange };

        l->obbs(transform, obbs);

        // if requested, hide extra labels indicated by transition.selected < 0
        if (_hideExtraLabels && l->options().selectTransition.time < 0) {
          l->occlude();
          l->skipTransitions();
          continue;
        }

        // Parent must have been processed earlier so at this point its
        // occlusion and anchor position is determined for the current frame.
        if (l->isChild()) {
            if (l->relative()->isOccluded()) {
                l->occlude();
                if (l->relative()->state() == Label::State::skip_transition) {
                    l->skipTransitions();
                }
                continue;
            }
        }

        // Skip label if another label of this repeatGroup is
        // within repeatDistance.
        if (l->options().repeatDistance > 0.f) {
            if (withinRepeatDistance(l)) {
                l->occlude();
                // If this label is not marked optional, then mark the relative label as occluded
                if (l->relative() && !l->options().optional) {
                    l->relative()->occlude();
                }
                continue;
            }
        }

        int anchorIndex = l->anchorIndex();

        // For each anchor
        do {
            if (l->isOccluded()) {
                // Update OBB for anchor fallback
                obbs.clear();

                l->obbs(transform, obbs);

                if (anchorIndex == l->anchorIndex()) {
                    // Reached first anchor again
                    break;
                }
            }

            l->occlude(false);

            // Occlude label when its obbs intersect with a previous label.
            for (auto& obb : obbs) {
                m_isect2d.intersect(obb.getExtent(), [&](auto& a, auto& b) {
                        size_t other = reinterpret_cast<size_t>(b.m_userData);

                        if (!intersect(obb, m_obbs[other])) {
                            return true;
                        }
                        // Ignore intersection with relative label
                        Label* other_label = m_obbLabels[other];
                        if (l->relative() && l->relative() == other_label) {
                            return true;
                        }
                        // stable_labels: ignore labels occluded after insertion (parent hidden because its
                        //  non-optional child found no place), which otherwise leave ghost boxes in the grid
                        if (m_stableLabels && other_label->isOccluded()) {
                            return true;
                        }
                        l->occlude();
                        // for now, we're using selection transition time > 0 (previously unused style
                        //  param) to indicate a marker which should immediately hide all colliding labels
                        // in the future, we could use it to specify a (faster) hide transition in this case
                        if (l->state() != Label::State::sleep && other_label->options().selectTransition.time > 0) {
                            l->skipTransitions();
                        }
                        return false;

                    }, false);

                if (l->isOccluded()) { break; }

                // stable_labels: hidden labels may not take space vacated recently by another label
                if (entry.hiddenOld) {
                    for (auto& v : m_vacated) {
                        if (v.first == l || v.first == l->relative()) { continue; }
                        if (intersect(obb, v.second)) { l->occlude(); break; }
                    }
                    if (l->isOccluded()) { break; }
                }
            }
        } while (l->isOccluded() && l->nextAnchor());

        // At this point, the label has a relative that is visible,
        // if it is not an optional label, turn the relative to occluded
        if (l->isOccluded()) {
            if (l->relative() && !l->options().optional) {
                l->relative()->occlude();
                if (l->state() == Label::State::skip_transition) {
                    l->relative()->skipTransitions();
                }
            }
        } else {
            // Insert into ISect2D grid
            int obbPos = entry.obbsRange.start;
            m_obbLabels.resize(m_obbs.size());  // m_obbs grows as we go
            for (auto& obb : obbs) {
                auto aabb = obb.getExtent();
                m_obbLabels[obbPos] = l;
                aabb.m_userData = reinterpret_cast<void*>(obbPos++);
                m_isect2d.insert(aabb);
            }

            if (l->options().repeatDistance > 0.f) {
                m_repeatGroups[l->options().repeatGroup].push_back(l);
            }
        }
    }
}

bool LabelManager::withinRepeatDistance(Label *_label) {
    float rd = _label->options().repeatDistance;
    float threshold2 = rd*rd;

    auto it = m_repeatGroups.find(_label->options().repeatGroup);
    if (it != m_repeatGroups.end()) {
        for (auto* ll : it->second) {
            if (m_stableLabels && ll->isOccluded()) { continue; }  // ghost (see handleOcclusions())
            float d2 = glm::distance2(_label->screenCenter(), ll->screenCenter());
            if (d2 < threshold2) {
                return true;
            }
        }
    }
    return false;
}

void LabelManager::updateLabelSet(const View& _view, float _dt, const Scene& _scene,
                            const std::vector<std::shared_ptr<Tile>>& _tiles,
                            const std::vector<std::unique_ptr<Marker>>& _markers,
                            bool _onlyRender) {

    m_transforms.clear();
    m_obbs.clear();

    auto _viewState = _view.state();
    /// Collect and update labels from visible tiles
    updateLabels(_viewState, _dt, _scene, _tiles, _markers, _onlyRender);
    if (_onlyRender) { return; }

    m_stableLabels = getDebugFlag(DebugFlags::stable_labels);

    /// Mark labels to skip transitions; stable_labels: before sorting, since incumbency uses it (w/o the flag,
    ///  after sorting as before, so the flag can be compared w/ the original placement: priorityComparator() uses
    ///  visibleState(), which includes skip_transition)

    bool zoomCrossed = int(m_lastZoom) != int(_viewState.zoom);
    if (m_stableLabels) {
        if (zoomCrossed) { skipTransitions(_scene, _tiles, *_scene.tileManager(), _viewState.zoom); }
        for (auto& entry : m_labels) { entry.hiddenOld = entry.tile && hiddenOld(entry.label); }
    }

    // stable: labels that tie keep the order they were added in, the same in every run
    std::stable_sort(m_labels.begin(), m_labels.end(), LabelManager::priorityComparator);

    if (!m_stableLabels && zoomCrossed) {
        skipTransitions(_scene, _tiles, *_scene.tileManager(), _viewState.zoom);
    }

    m_isect2d.resize({_viewState.viewportSize.x / 256, _viewState.viewportSize.y / 256},
                     {_viewState.viewportSize.x, _viewState.viewportSize.y});

    handleOcclusions(_viewState, _scene.hideExtraLabels);

    // stable_labels: track labels hidden after being shown (state is still last frame's here), whose space stays
    //  reserved while zoom is within vacateZoom of the zoom then and the label hasn't moved by its size (pans);
    //  0.2 and 0.3 gave about the same results
    if (m_stableLabels) {
        const float vacateZoom = 0.2f;
        for (auto& entry : m_labels) {
            Label* l = entry.label;
            if (!l->isOccluded()) { l->m_vacatedZoom = -1; }
            else if (l->state() & (Label::State::visible | Label::State::fading_in)) {
                l->m_vacatedZoom = _viewState.zoom;
                l->m_vacatedPos = l->screenCenter();
            } else if (l->m_vacatedZoom >= 0 && (std::abs(_viewState.zoom - l->m_vacatedZoom) >= vacateZoom ||
                    glm::distance(l->screenCenter(), l->m_vacatedPos) > std::max(l->dimension().x, l->dimension().y))) {
                l->m_vacatedZoom = -1;
            }
        }
    }

    // stable_labels: fades out also advance w/ zoom-out distance, so a label fading out is gone after its hide
    //  time or after zooming out by fadeZoom, whichever comes first (on a quick zoom-out from a dense area, many
    //  labels start fading within a fraction of a second and pile up, since fading labels don't collide)
    const float fadeZoom = 0.3f;
    float zoomOut = m_stableLabels ? std::max(0.f, m_lastZoom - _viewState.zoom) : 0.f;

    // Update label state
    for (auto& entry : m_labels) {
        //if (m_lastZoom < _viewState.zoom && entry.label->isOccluded() && !entry.label->occludedLastFrame()) {
        //    LOGD("Label hidden on zoom in: %s (%d labels)", entry.label->debugTag.c_str(), int(m_labels.size()));
        //}
        Label* l = entry.label;
        float dt = _dt;
        if (zoomOut > 0 && l->state() == Label::State::fading_out) {
            dt += l->options().hideTransition.time * zoomOut/fadeZoom;
        }
        m_needUpdate |= l->evalState(dt);
    }

    // stable: labels that tie keep their priority order
    std::stable_sort(m_labels.begin(), m_labels.end(), LabelManager::zOrderComparator);

    Label::AABB screenBounds{0, 0, _viewState.viewportSize.x, _viewState.viewportSize.y};

    auto* elevManager = _scene.elevationManager();
    int markerMinZ = elevManager && !_tiles.empty() ? std::min(int(_tiles.back()->getID().z), 14) : 0;
    // Update label meshes
    for (auto& entry : m_labels) {

        // show alt marker if (non-optional part of) marker is occluded
        if (entry.label->isOccluded() && entry.marker
                && entry.marker->altMarker && !entry.label->options().optional) {
            Marker* alt = entry.marker->altMarker;
            if (alt->altMeshAdded) { continue; }  // already shown
            alt->altMeshAdded = true;
            Style* style = getStyleById(_scene, alt->styleId());
            auto labels = alt->mesh() ? alt->mesh()->asLabelSet() : nullptr;
            if (!style || !labels) { continue; }
            for (auto& label : labels->getLabels()) {
                if (label->canOcclude()) {
                    LOGE("Alt marker styling must set collide: false");
                    const_cast<Label::Options&>(label->options()).collide = false;  // fix invalid state
                }
            }

            if (elevManager) { elevManager->setMinZoom(markerMinZ); }
            processLabelUpdate(_viewState, labels, style, nullptr, alt, elevManager, _dt, false);
            if (elevManager) { elevManager->setMinZoom(0); }
            continue;
        }

        if (!entry.label->visibleState()) { continue; }

        ScreenTransform transform { m_transforms, entry.transformRange };

        for (auto& obb : OBBBuffer{ m_obbs, entry.obbsRange }) {

            if (obb.getExtent().intersect(screenBounds)) {
                entry.label->addVerticesToMesh(transform, _viewState.viewportSize);
                break;
            }
        }
    }
    m_lastZoom = _viewState.zoom;
    m_lastViewPos = glm::dvec2(_view.getPosition());
    m_lastViewProj = _view.getViewProjectionMatrix();
}

void LabelManager::drawDebug(RenderState& rs, const View& _view) {

    if (!Tangram::getDebugFlag(Tangram::DebugFlags::labels)) {
        return;
    }

    // m_labels' transformRange and obbsRange are only valid after a full update: an onlyRender update clears
    //  m_obbs and refills m_transforms with other data, so recompute screen transform and OBBs here (view and
    //  tiles are unchanged since this frame's update, so this rewrites the same cached values on the label)
    auto viewState = _view.state();
    ScreenTransform::Buffer transforms;
    std::vector<OBB> obbs;

    for (auto& entry : m_labels) {
        auto* label = entry.label;

        if (label->type() == Label::Type::debug) { continue; }

        Range transformRange, obbsRange;
        ScreenTransform transform { transforms, transformRange };
        const glm::mat4& mvp = entry.tile ? entry.tile->mvp() : entry.marker->modelViewProjectionMatrix();
        if (!label->updateScreenTransform(mvp, viewState, nullptr, transform)) { continue; }
        OBBBuffer labelObbs { obbs, obbsRange };
        label->obbs(transform, labelObbs);

        glm::vec2 sp = label->screenCenter();

        // draw bounding box
        switch (label->state()) {
        case Label::State::sleep:
            Primitives::setColor(rs, 0x0000ff);
            break;
        case Label::State::visible:
            Primitives::setColor(rs, 0x000000);
            break;
        case Label::State::none:
            Primitives::setColor(rs, 0x0000ff);
            break;
        case Label::State::dead:
            Primitives::setColor(rs, 0xff00ff);
            break;
        case Label::State::fading_in:
            Primitives::setColor(rs, 0xffff00);
            break;
        case Label::State::fading_out:
            Primitives::setColor(rs, 0xff0000);
            break;
        default:
            Primitives::setColor(rs, 0x999999);
        }

#if DEBUG_OCCLUSION
        if (label->isOccluded()) {
            Primitives::setColor(rs, 0xff0000);
            if (label->occludedLastFrame()) {
                Primitives::setColor(rs, 0xffff00);
            }
        } else if (label->occludedLastFrame()) {
            Primitives::setColor(rs, 0x00ff00);
        } else {
            Primitives::setColor(rs, 0x000000);
        }
#endif

        for (auto& obb : labelObbs) {
            Primitives::drawPoly(rs, &(obb.getQuad())[0], 4);
        }

        if (obbsRange.length > 0 && label->relative() && label->relative()->visibleState()
                && !label->relative()->isOccluded()) {
            Primitives::setColor(rs, 0xff0000);
            Primitives::drawLine(rs, obbs[obbsRange.start].getCentroid(),
                                 label->relative()->screenCenter());
        }

        if (label->type() == Label::Type::curved) {
            //for (int i = entry.transform.start; i < entry.transform.end()-2; i++) {
            for (int i = transformRange.start; i < transformRange.end()-1; i++) {
                if (i % 2 == 0) {
                    Primitives::setColor(rs, 0xff0000);
                } else {
                    Primitives::setColor(rs, 0x0000ff);

                }
                Primitives::drawLine(rs, glm::vec2(transforms.points[i]),
                                     glm::vec2(transforms.points[i+1]));
            }
        }
#if 0
        // draw offset
        glm::vec2 rot = label->screenTransform().rotation;
        glm::vec2 offset = label->options().offset;
        if (label->relative()) { offset += label->relative()->options().offset; }
        offset = rotateBy(offset, rot);

        Primitives::setColor(rs, 0x000000);
        Primitives::drawLine(rs, sp, sp - glm::vec2(offset.x, -offset.y));
#endif

        // draw projected anchor point
        Primitives::setColor(rs, 0x0000ff);
        Primitives::drawRect(rs, sp - glm::vec2(1.f), sp + glm::vec2(1.f));

#if 0
        if (label->options().repeatGroup != 0 && label->state() == Label::State::visible) {
            size_t seed = 0;
            hash_combine(seed, label->options().repeatGroup);
            float repeatDistance = label->options().repeatDistance;

            Primitives::setColor(rs, seed);
            Primitives::drawLine(rs, label->screenCenter(),
                                 glm::vec2(repeatDistance, 0.f) + label->screenCenter());

            float off = M_PI / 6.f;
            for (float pad = 0.f; pad < M_PI * 2.f; pad += off) {
                glm::vec2 p0 = glm::vec2(cos(pad), sin(pad)) * repeatDistance
                    + label->screenCenter();
                glm::vec2 p1 = glm::vec2(cos(pad + off), sin(pad + off)) * repeatDistance
                    + label->screenCenter();
                Primitives::drawLine(rs, p0, p1);
            }
        }
#endif
    }

    glm::vec2 split(_view.getWidth() / 256, _view.getHeight() / 256);
    glm::vec2 res(_view.getWidth(), _view.getHeight());
    const short xpad = short(ceilf(res.x / split.x));
    const short ypad = short(ceilf(res.y / split.y));

    Primitives::setColor(rs, 0x7ef586);
    short x = 0, y = 0;
    for (int j = 0; j < split.y; ++j) {
        for (int i = 0; i < split.x; ++i) {
            AABB cell(x, y, x + xpad, y + ypad);
            Primitives::drawRect(rs, {x, y}, {x + xpad, y + ypad});
            x += xpad;
            if (x >= res.x) {
                x = 0;
                y += ypad;
            }
        }
    }
}

}

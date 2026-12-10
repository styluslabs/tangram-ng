#pragma once

#include "labels/label.h"
#include "labels/textLabel.h"

#include "util/glm.h"
#include <cmath>

namespace Tangram {

class TextLabels;
class TextStyle;

class CurvedLabel : public TextLabel {

public:

    struct VertexAttributes {
        uint32_t fill;
        uint32_t stroke;
        uint8_t fontScale;
        uint32_t selectionColor;
    };

    using ModelTransform = std::vector<glm::vec3>;

    CurvedLabel(ModelTransform _modelTransform, Label::Options _options, float _prio,
                TextLabel::VertexAttributes _attrib, glm::vec2 _dim,
                TextLabels& _labels, TextRange _textRanges,
                TextLabelProperty::Align _preferedAlignment, size_t _anchorPoint)

        : TextLabel({{}}, Label::Type::curved, _options, _attrib,
                    _dim, _labels, _textRanges, _preferedAlignment),
          m_modelTransform(std::move(_modelTransform)),
          m_anchorPoint(_anchorPoint),
          m_screenAnchorPoint(_anchorPoint),
          m_prio(_prio) {

        applyAnchor(m_options.anchors[0]);
    }

    bool updateScreenTransform(const glm::mat4& _mvp, const ViewState& _viewState,
                               const AABB* _bounds, ScreenTransform& _transform) override;

    bool setElevation(ElevationManager& elevMgr, glm::dvec2 origin, double scale) override;

    void obbs(ScreenTransform& _transform, OBBBuffer& _obbs) const override;

    void addVerticesToMesh(ScreenTransform& _transform, const glm::vec2& _screenSize) override;

    void applyAnchor(LabelProperty::Anchor _anchor) override;

    float candidatePriority() const override {
        return m_prio;
    }

    glm::vec3 modelCenter() const override {
        return m_modelTransform[m_anchorPoint];
    }

    // if set (meters), used by setElevation() instead of terrain elevation, e.g. contour level for contour
    //  labels, which may be below ElevationManager::m_minElevation (seafloor contours w/ bathymetry)
    float m_fixedElevation = NAN;

protected:

    ModelTransform m_modelTransform;

    const size_t m_anchorPoint;

    size_t m_screenAnchorPoint;

    float m_prio = 0;
};

}

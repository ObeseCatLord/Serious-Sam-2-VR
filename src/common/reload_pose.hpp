#pragma once
#include "model_tree.hpp"

namespace ss2vr {
// Only replace the animated part of a local skin matrix. Keep any
// renderer-side placement (including a left-handed reflection) intact.
inline bool reloadSkin(const Matrix34 &skin,const Matrix34 &animated,
                       const Matrix34 &relative,Matrix34 &out) {
    Matrix34 undo;
    if(!affineInverse(animated,undo))return false;
    out=affineMultiply(affineMultiply(skin,undo),relative);
    return finiteMatrix(out);
}
}

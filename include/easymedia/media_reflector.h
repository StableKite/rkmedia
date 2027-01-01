// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef EASYMEDIA_MEDIA_REFLECTOR_H_
#define EASYMEDIA_MEDIA_REFLECTOR_H_

#include "key_string.h"
#include "reflector.h"

#include <algorithm>

#define DEFINE_MEDIA_CHILD_FACTORY(REAL_PRODUCT, IDENTIFIER,                   \
                                   FINAL_EXPOSE_PRODUCT, PRODUCT)              \
  DEFINE_CHILD_FACTORY(                                                        \
      REAL_PRODUCT, IDENTIFIER, FINAL_EXPOSE_PRODUCT, PRODUCT,                 \
                                                                               \
      public                                                                   \
      :                                                                        \
                                                                               \
      virtual bool AcceptRules(const std::map<std::string, std::string> &map)  \
          const override;                                                      \
                                                                               \
      /* common type: "video", "audio", "image", "stream", etc.                \
         Even "video && audio".                                                \
         Empty "" means any type while nullptr means nothing.                  \
         self-defined type: "video:h264", etc.                                 \
         more ref to media_type.h */                                           \
      static const char *ExpectedInputDataType();                              \
      static const char *OutPutDataType();                                     \
                                                                               \
      )

#define DEFINE_MEDIA_CHILD_FACTORY_EXTRA(REAL_PRODUCT)                         \
  bool REAL_PRODUCT##Factory::AcceptRules(                                     \
      const std::map<std::string, std::string> &map) const {                   \
    auto matches = [&map](const char *key, const char *types) {                \
      const auto it = map.find(key);                                           \
      if (it == map.end())                                                     \
        return types == nullptr;                                               \
      return it->second.empty() ||                                             \
             has_intersection(it->second.c_str(), types, nullptr);             \
    };                                                                         \
    return matches(KEY_INPUTDATATYPE, ExpectedInputDataType()) &&              \
           matches(KEY_OUTPUTDATATYPE, OutPutDataType());                       \
  }

#define DEFINE_MEDIA_NEW_PRODUCT_BY(REAL_PRODUCT, PRODUCT, COND)               \
  std::shared_ptr<PRODUCT> FACTORY(REAL_PRODUCT)::NewProduct(                  \
      const char *param) {                                                     \
    auto ret = std::make_shared<REAL_PRODUCT>(param);                          \
    if (ret && ret->COND)                                                      \
      return nullptr;                                                          \
    return ret;                                                                \
  }

#endif // #ifndef EASYMEDIA_MEDIA_REFLECTOR_H_

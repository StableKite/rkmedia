// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef EASYMEDIA_REFLECTOR_H_
#define EASYMEDIA_REFLECTOR_H_

#include <algorithm>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "utils.h"

// all come the external interface
#define REFLECTOR(PRODUCT) PRODUCT##Reflector

// use internally
#define FACTORY(PRODUCT) PRODUCT##Factory

// macro of declare reflector
#define DECLARE_REFLECTOR(PRODUCT)                                             \
  class PRODUCT;                                                               \
  class PRODUCT##Factory;                                                      \
  class _API PRODUCT##Reflector {                                              \
  public:                                                                      \
    static const char *FindFirstMatchIdentifier(const char *rules);            \
    static bool IsMatch(const char *identifier, const char *rules);            \
    template <class T>                                                         \
    static std::shared_ptr<T> Create(const char *request,                      \
                                     const char *param = nullptr) {            \
      if (!IsDerived<T, PRODUCT>::Result) {                                    \
        printf("The template class type is not derived of required type\n");   \
        return nullptr;                                                        \
      }                                                                        \
                                                                               \
      if (!request)                                                            \
        return nullptr;                                                        \
      const char *identifier = PRODUCT##Factory::Parse(request);               \
      if (!identifier)                                                         \
        return nullptr;                                                        \
                                                                               \
      if (const auto *f = LookupFactory(identifier)) {                         \
        if (!T::Compatible(f)) {                                               \
          printf("%s is not compatible with the template\n", request);         \
          return nullptr;                                                      \
        }                                                                      \
        return std::static_pointer_cast<T>(                                    \
            const_cast<PRODUCT##Factory *>(f)->NewProduct(param));             \
      }                                                                        \
      printf("%s is not Integrated\n", request);                               \
      return nullptr;                                                          \
    }                                                                          \
    static void RegisterFactory(std::string identifier,                        \
                                const PRODUCT##Factory *factory);              \
    static void DumpFactories();                                               \
                                                                               \
  private:                                                                     \
    PRODUCT##Reflector() = default;                                            \
    ~PRODUCT##Reflector() = default;                                           \
    PRODUCT##Reflector(const PRODUCT##Reflector &) = delete;                   \
    PRODUCT##Reflector &operator=(const PRODUCT##Reflector &) = delete;        \
                                                                               \
    static const PRODUCT##Factory *LookupFactory(const char *identifier);      \
    static std::map<std::string, const PRODUCT##Factory *> &Factories();       \
  };

// macro of define reflector
#define DEFINE_REFLECTOR(PRODUCT)                                              \
  std::map<std::string, const PRODUCT##Factory *> &                            \
  PRODUCT##Reflector::Factories() {                                            \
    static std::map<std::string, const PRODUCT##Factory *> factories;          \
    return factories;                                                          \
  }                                                                            \
  static std::mutex &PRODUCT##RegistryMutex() {                                \
    static std::mutex mutex;                                                   \
    return mutex;                                                              \
  }                                                                            \
  const PRODUCT##Factory *PRODUCT##Reflector::LookupFactory(                   \
      const char *identifier) {                                                \
    if (!identifier)                                                           \
      return nullptr;                                                          \
    std::lock_guard<std::mutex> guard(PRODUCT##RegistryMutex());               \
    const auto &factories = Factories();                                       \
    const auto it = factories.find(identifier);                                \
    return it != factories.end() ? it->second : nullptr;                       \
  }                                                                            \
  const char *PRODUCT##Reflector::FindFirstMatchIdentifier(                    \
      const char *rules) {                                                     \
    /* Entries are never erased. Invoke plugin code after unlocking. */        \
    std::vector<std::pair<const char *, const PRODUCT##Factory *>> entries;    \
    {                                                                          \
      std::lock_guard<std::mutex> guard(PRODUCT##RegistryMutex());             \
      const auto &factories = Factories();                                     \
      entries.reserve(factories.size());                                       \
      for (const auto &it : factories)                                         \
        entries.emplace_back(it.first.c_str(), it.second);                     \
    }                                                                          \
    for (const auto &entry : entries)                                          \
      if (entry.second->AcceptRules(rules))                                    \
        return entry.first;                                                    \
    return nullptr;                                                            \
  }                                                                            \
  bool PRODUCT##Reflector::IsMatch(const char *identifier,                     \
                                   const char *rules) {                        \
    const auto *factory = LookupFactory(identifier);                           \
    return factory && factory->AcceptRules(rules);                             \
  }                                                                            \
  void PRODUCT##Reflector::RegisterFactory(std::string identifier,             \
                                           const PRODUCT##Factory *factory) {  \
    if (!factory)                                                              \
      return;                                                                  \
    std::lock_guard<std::mutex> guard(PRODUCT##RegistryMutex());               \
    if (!Factories().emplace(identifier, factory).second)                      \
      printf("repeated identifier : %s\n", identifier.c_str());                \
  }                                                                            \
  void PRODUCT##Reflector::DumpFactories() {                                   \
    std::lock_guard<std::mutex> guard(PRODUCT##RegistryMutex());               \
    const auto &factories = Factories();                                       \
    printf("\n%s:\n", #PRODUCT);                                               \
    for (auto &it : factories) {                                               \
      printf(" %s", it.first.c_str());                                         \
    }                                                                          \
    printf("\n\n");                                                            \
  }

// macro of declare base factory
#define DECLARE_FACTORY(PRODUCT)                                               \
  class PRODUCT;                                                               \
  class PRODUCT##Factory {                                                     \
  public:                                                                      \
    virtual const char *Identifier() const = 0;                                \
    static _API const char *Parse(const char *request);                        \
    virtual std::shared_ptr<PRODUCT> NewProduct(const char *param) = 0;        \
    bool AcceptRules(const char *rules) const {                                \
      std::map<std::string, std::string> map;                                  \
      if (!parse_media_param_map(rules, map))                                  \
        return false;                                                          \
      return AcceptRules(map);                                                 \
    }                                                                          \
    virtual bool                                                               \
    AcceptRules(const std::map<std::string, std::string> &map) const = 0;      \
                                                                               \
  protected:                                                                   \
    PRODUCT##Factory() = default;                                              \
    virtual ~PRODUCT##Factory() = default;                                     \
                                                                               \
  private:                                                                     \
    PRODUCT##Factory(const PRODUCT##Factory &) = delete;                       \
    PRODUCT##Factory &operator=(const PRODUCT##Factory &) = delete;            \
  };

#define DEFINE_FACTORY_COMMON_PARSE(PRODUCT)                                   \
  const char *PRODUCT##Factory::Parse(const char *request) { return request; }

#define FACTORY_IDENTIFIER_DEFINITION(IDENTIFIER)                              \
  const char *Identifier() const override { return IDENTIFIER; }

#define FACTORY_INSTANCE_DEFINITION(FACTORY)                                   \
  static const FACTORY &Instance() {                                           \
    static const FACTORY object;                                               \
    return object;                                                             \
  }

#define FACTORY_REGISTER(FACTORY, REFLECTOR, FINAL_EXPOSE_PRODUCT)             \
  class Register_##FACTORY {                                                   \
  public:                                                                      \
    Register_##FACTORY() {                                                     \
      const FACTORY &obj = FACTORY::Instance();                                \
      REFLECTOR::RegisterFactory(obj.Identifier(), &obj);                      \
      FINAL_EXPOSE_PRODUCT::RegisterFactory(&obj);                             \
    }                                                                          \
  };                                                                           \
  Register_##FACTORY reg_##FACTORY;

#define DEFINE_ERR_GETSET()                                                    \
protected:                                                                     \
  class ErrGetSet {                                                            \
  public:                                                                      \
    ErrGetSet() : err_val(0) {}                                                \
    void Set(int val) { err_val = val; }                                       \
    int Get() { return err_val; }                                              \
                                                                               \
  private:                                                                     \
    int err_val;                                                               \
  };                                                                           \
  ErrGetSet IErr;                                                              \
                                                                               \
public:                                                                        \
  void SetError(int val) { IErr.Set(val); }                                    \
  int GetError() { return IErr.Get(); }

#define DECLARE_PART_FINAL_EXPOSE_PRODUCT(PRODUCT)                             \
public:                                                                        \
  static bool Compatible(const PRODUCT##Factory *factory);                     \
  static void RegisterFactory(const PRODUCT##Factory *factory);                \
                                                                               \
private:                                                                       \
  static std::list<const PRODUCT##Factory *> &CompatibleFactories();

#define DEFINE_PART_FINAL_EXPOSE_PRODUCT(FINAL_EXPOSE_PRODUCT, PRODUCT)        \
  std::list<const PRODUCT##Factory *> &                                        \
  FINAL_EXPOSE_PRODUCT::CompatibleFactories() {                                \
    static std::list<const PRODUCT##Factory *> factories;                      \
    return factories;                                                          \
  }                                                                            \
  static std::mutex &FINAL_EXPOSE_PRODUCT##CompatibilityMutex() {              \
    static std::mutex mutex;                                                   \
    return mutex;                                                              \
  }                                                                            \
  bool FINAL_EXPOSE_PRODUCT::Compatible(const PRODUCT##Factory *factory) {     \
    std::lock_guard<std::mutex> guard(                                         \
        FINAL_EXPOSE_PRODUCT##CompatibilityMutex());                           \
    const auto &factories = CompatibleFactories();                             \
    return std::find(factories.begin(), factories.end(), factory) !=           \
           factories.end();                                                    \
  }                                                                            \
  void FINAL_EXPOSE_PRODUCT::RegisterFactory(                                  \
      const PRODUCT##Factory *factory) {                                       \
    if (!factory)                                                              \
      return;                                                                  \
    std::lock_guard<std::mutex> guard(                                         \
        FINAL_EXPOSE_PRODUCT##CompatibilityMutex());                           \
    auto &factories = CompatibleFactories();                                   \
    if (std::find(factories.begin(), factories.end(), factory) ==              \
        factories.end())                                                       \
      factories.push_back(factory);                                            \
  }

// macro of define child factory
// EXTRA_CODE: extra class declaration
#define DEFINE_CHILD_FACTORY(REAL_PRODUCT, IDENTIFIER, FINAL_EXPOSE_PRODUCT,   \
                             PRODUCT, EXTRA_CODE)                              \
  class REAL_PRODUCT##Factory : public PRODUCT##Factory {                      \
  public:                                                                      \
    FACTORY_IDENTIFIER_DEFINITION(IDENTIFIER)                                  \
    std::shared_ptr<PRODUCT> NewProduct(const char *param) override;           \
    FACTORY_INSTANCE_DEFINITION(REAL_PRODUCT##Factory)                         \
                                                                               \
  private:                                                                     \
    REAL_PRODUCT##Factory() = default;                                         \
    ~REAL_PRODUCT##Factory() = default;                                        \
    EXTRA_CODE                                                                 \
  };                                                                           \
                                                                               \
  FACTORY_REGISTER(REAL_PRODUCT##Factory, PRODUCT##Reflector,                  \
                   FINAL_EXPOSE_PRODUCT)

#endif // EASYMEDIA_REFLECTOR_H_

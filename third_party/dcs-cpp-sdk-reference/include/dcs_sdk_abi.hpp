/*
 * dcs_sdk_abi.hpp
 * Binary-verified Win64 MSVC C++20 ABI definitions, core engine types, dynamic symbol/vtable/IAT
 * utilities, and exact-sizeof/exact-vtable base classes for DCS World 2.9.x (bin-mt).
 *
 * REQUIRED COMPILER: MSVC x64 (cl.exe /MD /std:c++20 /EHsc) or clang-cl x64 MSVC ABI target.
 * Do NOT compile with MinGW/Itanium C++ ABI when interoperating with DCS C++ classes!
 */
#pragma once

#if !defined(_MSC_VER) || !defined(_M_X64)
#error "DCS World C++ SDK requires 64-bit MSVC ABI (_MSC_VER && _M_X64)."
#endif

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <type_traits>
#include <unordered_map>

#define DCS_DLLIMPORT __declspec(dllimport)

struct lua_State;
using ObjectID = std::uint32_t; /* Verified: SDK_Perso Registered.h:11 (stored at MovingObject + 0x1C) */

/* ============================================================================
 * 1. CORE GEOMETRY & TRANSFORM TYPES (osg, Math, wPosition3)
 * ============================================================================ */

/*
 * CRITICAL MSVC MANGLING NOTE:
 * In DCS World binaries, osg::Vec*, osg::Matrix*, osg::BoundingBoxImpl, Math::Vector, and Math::Polar
 * are mangled as 'class' ('V'), NOT 'struct' ('U')! Always declare them with 'class { public: ... }'.
 */
namespace osg {
class Vec2i { public: int32_t x, y; };
class Vec2f { public: float   x, y; };
class Vec3f { public: float   x, y, z; };
class Vec3d { public: double  x, y, z; };
class Vec4f { public: float   x, y, z, w; };
class Matrixf { public: float  m[4][4]; };
class Matrixd { public: double m[4][4]; };

template <typename VecT>
class BoundingBoxImpl {
public:
    VecT _min;
    VecT _max;
};
} // namespace osg

static_assert(sizeof(osg::Vec3f) == 12, "osg::Vec3f size mismatch");
static_assert(sizeof(osg::Vec3d) == 24, "osg::Vec3d size mismatch");
static_assert(sizeof(osg::Matrixf) == 64, "osg::Matrixf size mismatch");
static_assert(sizeof(osg::Matrixd) == 128, "osg::Matrixd size mismatch");

namespace Math {
template <int N, typename T>
class Vector {
public:
    T v[N];
};
class Polar {
public:
    double distance;
    double azimuth;
    double elevation;
};
} // namespace Math

/*
 * CRITICAL BINARY LAYOUT NOTE (verified against Transport.dll!woShip::Position):
 * wPosition3<T> uses 4-element (16-byte float / 32-byte double) row alignment:
 *   x-axis (forward): [0..2], pad [3]
 *   y-axis (up):      [4..6], pad [7]
 *   z-axis (right):   [8..10], pad [11]
 *   p (translation):  [12..14] (world X=North, Y=Alt, Z=East), pad [15]
 * Total size: 64 bytes (0x40) for wPosition3<float>, 128 bytes (0x80) for wPosition3<double>.
 * Returning wPosition3<T> by value ALWAYS uses Win64 hidden sret pointer (RDX on member calls)!
 */
template <typename T>
class wPosition3 {
public:
    T x[3]; T pad_x;
    T y[3]; T pad_y;
    T z[3]; T pad_z;
    T p[3]; T pad_p;
};
static_assert(sizeof(wPosition3<float>)  == 0x40, "wPosition3<float> must be 64 bytes");
static_assert(sizeof(wPosition3<double>) == 0x80, "wPosition3<double> must be 128 bytes");

/* ============================================================================
 * 2. EAGLE DYNAMICS STL & SMART POINTER TYPES (ed::vector, ed::basic_string, ed::Ptr)
 * ============================================================================ */

namespace ed {

template <typename T>
class allocator {
public:
    using value_type = T;
    allocator() noexcept = default;
    template <typename U> allocator(const allocator<U>&) noexcept {}
    T* allocate(size_t n);
    void deallocate(T* p, size_t n) noexcept;
};

/*
 * ed::vector<T> — 24 bytes (0x18), standard 3-pointer [begin, end, capacity] layout.
 * Read-only traversal is 100% safe from any module; mutating push_back/resize must run
 * through edCore/CockpitBase methods because backing memory uses ed::allocator!
 */
template <typename T>
class vector {
public:
    T* begin_ptr    = nullptr;
    T* end_ptr      = nullptr;
    T* capacity_ptr = nullptr;

    size_t   size()  const noexcept { return static_cast<size_t>(end_ptr - begin_ptr); }
    bool     empty() const noexcept { return begin_ptr == end_ptr; }
    const T* begin() const noexcept { return begin_ptr; }
    const T* end()   const noexcept { return end_ptr; }
    T*       begin() noexcept       { return begin_ptr; }
    T*       end()   noexcept       { return end_ptr; }
    const T& operator[](size_t i) const noexcept { return begin_ptr[i]; }
    T&       operator[](size_t i) noexcept       { return begin_ptr[i]; }
};
static_assert(sizeof(vector<void*>) == 0x18, "ed::vector must be 24 bytes");

/*
 * ed::basic_string<char> (ed::string) — 32 bytes (0x20), MSVC Release SSO-15 layout:
 *   +0x00..+0x0F: union { char sso_buf[16]; char* heap_ptr; }
 *   +0x10..+0x17: size_t length
 *   +0x18..+0x1F: size_t capacity (<= 15 means inline sso_buf; > 15 means heap_ptr via ed::allocator)
 *
 * CRITICAL HEAP RULE:
 *   - Strings <= 15 chars live entirely inline (zero heap allocation; safe to construct on stack).
 *   - For strings > 15 chars passed into DCS, initialize empty (capacity = 15) and call
 *     edCore.dll!?format@?$basic_string@D@ed@@QEAAAEAV12@PEBDZZ so ed::allocator owns heap_ptr!
 */
template <typename CharT = char>
class basic_string {
public:
    union {
        CharT  sso_buf[16];
        CharT* heap_ptr;
    } storage{};
    size_t length   = 0;
    size_t capacity = 15;

    basic_string() noexcept { storage.sso_buf[0] = CharT(0); }

    /* Safe inline constructor for <= 15-char strings; for > 15 chars, call assign_via_edcore() */
    explicit basic_string(const char* s) noexcept {
        storage.sso_buf[0] = 0;
        if (!s) return;
        size_t n = std::strlen(s);
        if (n <= 15) {
            std::memcpy(storage.sso_buf, s, n + 1);
            length   = n;
            capacity = 15;
        } else {
            assign_via_edcore(s);
        }
    }

    /* Non-trivial destructor declaration forces MSVC x64 sret hidden-pointer ABI on return-by-value! */
    ~basic_string() noexcept {
        /* Note: if heap_ptr was allocated via edCore, call format("") to shrink or let DCS own it */
    }

    const CharT* c_str() const noexcept {
        return (capacity <= 15) ? storage.sso_buf : storage.heap_ptr;
    }
    [[nodiscard]] const CharT* data() const noexcept { return c_str(); }
    size_t size()  const noexcept { return length; }
    bool   empty() const noexcept { return length == 0; }

    void assign_via_edcore(const char* s) noexcept {
        HMODULE hCore = GetModuleHandleW(L"edCore.dll");
        if (!hCore) return;
        using FormatFn = basic_string<char>& (*)(basic_string<char>*, const char*, ...);
        static auto fn = reinterpret_cast<FormatFn>(
            GetProcAddress(hCore, "?format@?$basic_string@D@ed@@QEAAAEAV12@PEBDZZ"));
        if (fn) fn(reinterpret_cast<basic_string<char>*>(this), "%s", s ? s : "");
    }
};
using string = basic_string<char>;
static_assert(sizeof(string) == 0x20, "ed::string must be 32 bytes");
static_assert(alignof(string) == 8, "ed::string must be 8-byte aligned");

/*
 * ed::list<T, Alloc> — 16 bytes (0x10), MSVC Release (_ITERATOR_DEBUG_LEVEL == 0) circular doubly-linked list.
 * CRITICAL MANGLING NOTE: Mangled as 2-arg 'class' ('V?$list@T@V?$allocator@T@ed@@@ed@@') in wRadio.dll!
 */
template <typename T>
struct list_node {
    list_node<T>* next;
    list_node<T>* prev;
    T             value;
};

template <typename T, typename Alloc = allocator<T>>
class list {
public:
    list_node<T>* head = nullptr;
    size_t        size = 0;
};
static_assert(sizeof(list<void*>) == 0x10, "ed::list header must be 16 (0x10) bytes");

struct DefaultDeleter {};

/*
 * ed::Ptr<T, Deleter> — 8-byte intrusive reference-counted smart pointer.
 * CRITICAL WIN64 ABI RULE: Because ed::Ptr has a non-trivial destructor/copy-ctor, MSVC x64
 * passes a hidden return buffer pointer (RDX on member calls like DX11Renderer::getRenderTarget
 * and ccCockpitContext::get_control_by_name, RCX on free functions) instead of returning in RAX!
 * Declaring ~Ptr() below ensures your C++ compiler automatically emits the exact sret ABI.
 */
template <typename T, typename Deleter = DefaultDeleter>
class Ptr {
public:
    T* ptr = nullptr;
    Ptr() noexcept = default;
    Ptr(const Ptr&) noexcept = delete;
    ~Ptr() noexcept { /* Caller must release intrusive refcount via engine method if retained */ }
    T* get() const noexcept { return ptr; }
    T* operator->() const noexcept { return ptr; }
    explicit operator bool() const noexcept { return ptr != nullptr; }
};
static_assert(sizeof(Ptr<void>) == 8, "ed::Ptr<T> must be 8 bytes");

} // namespace ed

/* ============================================================================
 * 3. Lua::Config (edCore.dll RAII Wrapper — Verified 24-Byte Stack Object)
 * ============================================================================ */

namespace Lua {
class alignas(8) Config {
    unsigned char opaque_[24]{};
public:
    Config(lua_State* L, int stack_index = -1) noexcept {
        HMODULE h = GetModuleHandleW(L"edCore.dll");
        using CtorFn = void* (*)(void*, lua_State*, int);
        if (auto fn = reinterpret_cast<CtorFn>(GetProcAddress(h, "??0Config@Lua@@QEAA@PEAUlua_State@@H@Z")))
            fn(opaque_, L, stack_index);
    }
    ~Config() noexcept {
        HMODULE h = GetModuleHandleW(L"edCore.dll");
        using DtorFn = void (*)(void*);
        if (auto fn = reinterpret_cast<DtorFn>(GetProcAddress(h, "??1Config@Lua@@QEAA@XZ")))
            fn(opaque_);
    }
    Config(const Config&) = delete;
    Config& operator=(const Config&) = delete;
    void* raw() noexcept { return opaque_; }
};
static_assert(sizeof(Config) == 24, "Lua::Config buffer is 24 bytes");
} // namespace Lua

/* ============================================================================
 * 4. Common::Factory & Common::FactoryManager (edCore.dll Native Class Registration)
 *    Verified byte-for-byte from avSimplest.dll and AH-6L TGP.dll machine code!
 * ============================================================================ */

namespace Common {

class Identifier {
    void* value_ = nullptr; /* Verified 8-byte interned identifier pointer (avSimplest.dll @ 0x10E3) */
public:
    Identifier() noexcept = default;
    explicit Identifier(const char* class_name) noexcept {
        HMODULE h = GetModuleHandleW(L"edCore.dll");
        using CtorFn = Identifier* (*)(Identifier*, const char*);
        if (auto fn = reinterpret_cast<CtorFn>(GetProcAddress(h, "??0Identifier@Common@@QEAA@PEBD@Z")))
            fn(this, class_name);
    }
    void* raw() const noexcept { return value_; }
};
static_assert(sizeof(Identifier) == 0x08, "Common::Identifier must be 8 bytes");

class ISharedObject {
public:
    int32_t ref_count_ = 0; /* +0x08: Intrusive refcount (verified @ avSimplest.dll 0x107D & 0x112D) */
    int32_t pad_0C_    = 0; /* +0x0C */

    virtual void release_shared() noexcept { delete this; } /* slot[0] */
    virtual ~ISharedObject() = default;                     /* slot[1] (MSVC scalar deleting dtor) */

    void add_ref() noexcept { ++ref_count_; }
    void release_ref() noexcept {
        if (--ref_count_ == 0) release_shared();
    }
};
static_assert(sizeof(ISharedObject) == 0x10, "Common::ISharedObject must be 0x10 bytes");

class Identifiable : public ISharedObject {
public:
    void* identifier_  = nullptr; /* +0x10: Assigned from Identifier::raw() in Factory::createInstance */
    void* reserved_18_ = nullptr; /* +0x18 */
};
static_assert(sizeof(Identifiable) == 0x20, "Common::Identifiable is 0x20 bytes");

template <typename Base>
class FakeUnknown : public Base {
public:
    void release_shared() noexcept override {} /* slot[0] is 'ret 0' no-op on avDevice / ccIndicator! */
};

/*
 * Common::Factory — exact sizeof == 0x20 (32 bytes), exact 4-slot vtable:
 *   +0x00: vftable (4 slots: [0] release_shared, [1] ~Factory, [2] createInstance, [3] destroyInstance)
 *   +0x08: int32_t ref_count_ (from ISharedObject)
 *   +0x10: ListNode* identifiers_head_ (24-byte MSVC Release std::list<Common::Identifier> circular sentinel!)
 *   +0x18: size_t    identifiers_size_ (0)
 *
 * CRITICAL BINARY REQUIREMENT (verified @ avSimplest.dll 0x108B & AH-6L TGP.dll 0xD2D5):
 *   Before calling edCore.dll!Common::Factory::addIdentifier, +0x10 MUST point to a 24-byte (0x18)
 *   circular doubly-linked list sentinel node allocated via ::operator new(0x18) where
 *   head->next = head and head->prev = head. Leaving +0x10 nullptr will crash inside addIdentifier!
 */
class Factory : public ISharedObject {
protected:
    struct IdentifierListNode {
        IdentifierListNode* next;
        IdentifierListNode* prev;
        void*               id_val;
    };
    static_assert(sizeof(IdentifierListNode) == 0x18, "std::list<Identifier> node must be 0x18 bytes");

    IdentifierListNode* identifiers_head_ = nullptr; /* +0x10 */
    size_t              identifiers_size_ = 0;       /* +0x18 */
public:
    Factory() {
        auto* head = static_cast<IdentifierListNode*>(::operator new(sizeof(IdentifierListNode)));
        head->next   = head;
        head->prev   = head;
        head->id_val = nullptr;
        identifiers_head_ = head;
        identifiers_size_ = 0;
    }
    ~Factory() override {
        HMODULE h = GetModuleHandleW(L"edCore.dll");
        using BaseDtorFn = void (*)(Factory*);
        if (auto fn = reinterpret_cast<BaseDtorFn>(GetProcAddress(h, "??1Factory@Common@@UEAA@XZ"))) {
            fn(this); /* Frees identifiers_head_ and all inserted list nodes */
            identifiers_head_ = nullptr;
        }
    }
    virtual ISharedObject* createInstance(const Identifier& id) = 0; /* slot[2] */
    virtual void destroyInstance(ISharedObject* obj) {               /* slot[3] */
        if (obj) delete obj;
    }

    void addIdentifier(const Identifier& id) noexcept {
        HMODULE h = GetModuleHandleW(L"edCore.dll");
        using AddIdFn = void (*)(Factory*, const Identifier&);
        if (auto fn = reinterpret_cast<AddIdFn>(GetProcAddress(h, "?addIdentifier@Factory@Common@@QEAAXAEBVIdentifier@2@@Z")))
            fn(this, id);
    }
};
static_assert(sizeof(Factory) == 0x20, "Common::Factory must be 0x20 (32) bytes");

template <typename T>
class StandardFactory : public Factory {
public:
    /* Pass exact Lua creators[] string (e.g. "MyAvionicsDevice" or typeid(T).name()) */
    explicit StandardFactory(const char* lua_creator_name) : Factory() {
        this->add_ref(); /* Keep alive alongside static/module ownership */
        Identifier id(lua_creator_name);
        this->addIdentifier(id);
    }
    ISharedObject* createInstance(const Identifier& id) override {
        T* instance = new T();
        instance->identifier_ = id.raw();
        return instance;
    }
};

class FactoryManager : public ISharedObject {
public:
    /* Note: edCore.dll!getRegistry increments mgr->ref_count_ (+0x08); release_ref() after use! */
    static FactoryManager* acquire() noexcept {
        HMODULE h = GetModuleHandleW(L"edCore.dll");
        if (!h) return nullptr;
        using GetRegFn = void (*)(FactoryManager**);
        auto fn = reinterpret_cast<GetRegFn>(GetProcAddress(h, "?getRegistry@@YAXPEAPEAVFactoryManager@Common@@@Z"));
        FactoryManager* mgr = nullptr;
        if (fn) fn(&mgr);
        return mgr;
    }
    static void registerFactory(Factory* f) noexcept {
        if (auto* mgr = acquire()) {
            mgr->addFactory(f);
            mgr->release_ref();
        }
    }
    static void unregisterFactory(Factory* f) noexcept {
        if (auto* mgr = acquire()) {
            mgr->removeFactory(f);
            mgr->release_ref();
        }
    }
    void addFactory(Factory* f) noexcept {
        HMODULE h = GetModuleHandleW(L"edCore.dll");
        using AddFn = void (*)(FactoryManager*, Factory*);
        if (auto fn = reinterpret_cast<AddFn>(GetProcAddress(h, "?addFactory@FactoryManager@Common@@IEAAXPEAVFactory@2@@Z")))
            fn(this, f);
    }
    void removeFactory(Factory* f) noexcept {
        HMODULE h = GetModuleHandleW(L"edCore.dll");
        using RemFn = void (*)(FactoryManager*, Factory*);
        if (auto fn = reinterpret_cast<RemFn>(GetProcAddress(h, "?removeFactory@FactoryManager@Common@@QEAAXPEAVFactory@2@@Z")))
            fn(this, f);
    }
};

} // namespace Common

/* ============================================================================
 * 5. EXACT CockpitBase.dll BASE CLASS DECLARATIONS (sizeof & Vtable Verified!)
 *    Link against generated def/lib/CockpitBase.lib when subclassing in C++.
 * ============================================================================ */

namespace Graphics {
struct DynamicParam;
class ModelParser;
class effectState;
class Camera;
} // namespace Graphics
namespace Mail {
/* Verified bidirectional bitstream (SDK_Perso Core/inc/Mail/Stream.h:39-91).
 * Note: Mail::Writer::operator<< delegates directly to operator>>(Stream&, const_cast<T&>(t)). */
class Stream {
public:
    enum Mode { Read = 0, Write = 1 };
    virtual ~Stream() = default;
};
} // namespace Mail
template <typename T> class HeapVector;
enum TVScreenCondition : int;
class wMessage;

#pragma warning(push)
#pragma warning(disable : 4251 4275)

namespace cockpit {

class ccCockpitContext;
class Element;
class ccDrawable;
struct avDamageData;
struct indicator_viewport;
struct indicator_geometry;
struct Device_Mode { uint8_t level_1, level_2, level_3, level_4; };

class ccContextRelatedObject : public Common::FakeUnknown<Common::Identifiable> {};

/* Subobject at +0x20 on avDevice and ccIndicator (1 virtual slot) */
class avLuaRegistrable {
public:
    virtual void l_register_functions(lua_State* L, int table_idx) = 0; /* +0x20 slot[0] */
};

/* Subobject at +0x98 on avLuaDevice (8 virtual slots, sizeof == 0x28) */
class __declspec(dllimport) avBreakable {
    unsigned char breakable_fields_[0x20]{};
public:
    avBreakable();
    ~avBreakable();
    virtual void setflag_failure(bool);                                        /* slot[0] */
    virtual void setflag_ready(bool);                                          /* slot[1] */
    virtual bool getflag_failure() const;                                      /* slot[2] */
    virtual bool getflag_ready() const;                                        /* slot[3] */
    virtual void repair();                                                     /* slot[4] */
protected:
    virtual void check_damage(unsigned int, double, avDamageData&);            /* slot[5] */
    virtual bool set_damage(unsigned int, bool);                               /* slot[6] */
public:
    virtual bool set_failure(const ed::string&);                               /* slot[7] */
};
static_assert(sizeof(avBreakable) == 0x28, "cockpit::avBreakable must be 0x28 bytes");

/* Subobject at +0xB8 on avBaseRadio / +0x230 on eqLitening_TGP (3 virtual slots) */
class __declspec(dllimport) avBasicElectric {
public:
    avBasicElectric();
    virtual void setElecPower(bool);       /* slot[0] */
    virtual void switchElecOnOff();        /* slot[1] */
    virtual bool getElecPower() const;     /* slot[2] */
};

/*
 * cockpit::avDevice — Exact sizeof == 0x98 (152 bytes).
 * Primary vftable at +0x00 has 15 slots [0..14]; avLuaRegistrable vftable at +0x20 has 1 slot [0].
 * Link against CockpitBase.lib to inherit CockpitBase's default implementations!
 */
class __declspec(dllimport) avDevice : public ccContextRelatedObject, public avLuaRegistrable {
protected:
    unsigned char avDevice_storage_[0x98 - sizeof(ccContextRelatedObject) - sizeof(avLuaRegistrable)]{};
public:
    avDevice();
    ~avDevice() override;                                                                                      /* slot[1] */
    virtual void initialize(unsigned char id, const ed::string& name, const ed::string& script);               /* slot[2] */
    virtual void release();                                                                                    /* slot[3] */
    virtual void SetCommand(int command, float value) = 0;                                                     /* slot[4] */
    virtual void OnCockpitEvent(const ed::string& event, const HeapVector<Graphics::DynamicParam>& params);    /* slot[5] */
    virtual void update();                                                                                     /* slot[6] */
    virtual void post_initialize();                                                                            /* slot[7] */
    virtual bool checkCallbackKeyboard(int command, float& val);                                               /* slot[8] */
    virtual bool checkCallbackClickable(int command, float& val);                                              /* slot[9] */
    virtual bool checkAnimationConditions(int arg_num, int command, float& val);                               /* slot[10] */
    virtual void external_parse(Graphics::ModelParser&, const wPosition3<float>&, Graphics::effectState*);     /* slot[11] */
    virtual bool NetCrewMemberUpdateStream(unsigned char, unsigned char, Mail::Stream&);                       /* slot[12] */
protected:
    virtual void register_in_script(lua_State* L);                                                             /* slot[13] */
    virtual const char* l_metatable_name() const;                                                              /* slot[14] */
    void l_register_functions(lua_State* L, int table_idx) override;                                           /* +0x20 slot[0] */

public:
    unsigned char ID() const;
    bool is_active() const;
    void performClickableAction(int command, float value, bool echo_to_script);
protected:
    lua_State* ensured_Lua(const char* debug_tag);
};
static_assert(sizeof(avDevice) == 0x98, "cockpit::avDevice MUST be exactly 0x98 (152) bytes");

/*
 * cockpit::avLuaDevice — Exact sizeof == 0xC0 (192 bytes).
 * Subobjects: avDevice (+0x00..+0x97, +0x20 avLuaRegistrable) + avBreakable (+0x98..+0xBF).
 * Primary vftable at +0x00 has 15 slots [0..14].
 */
class __declspec(dllimport) avLuaDevice : public avDevice, public avBreakable {
public:
    avLuaDevice();
    ~avLuaDevice() override;
    void initialize(unsigned char id, const ed::string& name, const ed::string& script) override;
    void release() override;
    void SetCommand(int command, float value) override;
    void OnCockpitEvent(const ed::string& event, const HeapVector<Graphics::DynamicParam>& params) override;
    void update() override;
    bool checkAnimationConditions(int arg_num, int command, float& val) override;
    bool set_damage(unsigned int element, bool flag) override;
protected:
    void l_register_functions(lua_State* L, int table_idx) override;
private:
    void register_in_script(lua_State* L) override;
};
static_assert(sizeof(avLuaDevice) == 0xC0, "cockpit::avLuaDevice MUST be exactly 0xC0 (192) bytes");

/*
 * cockpit::ccDrawable & cockpit::ccIndicator — Exact sizeof(ccIndicator) == 0x670 (1,648 bytes).
 * Primary vftable at +0x00 has 41 slots [0..40]; avLuaRegistrable vftable at +0x20 has 1 slot [0].
 */
class __declspec(dllimport) ccDrawable : public ccContextRelatedObject {
public:
    ~ccDrawable() override;
    virtual void initialize(avDevice* controller, unsigned char id, const ed::string& script) = 0; /* slot[2] */
    virtual void post_initialize() = 0;                                                            /* slot[3] */
    virtual void release() = 0;                                                                    /* slot[4] */
    virtual void draw(unsigned char pass) = 0;                                                     /* slot[5] */
    virtual void draw() = 0;                                                                       /* slot[6] */
    virtual void draw_screenspace(bool flag) = 0;                                                  /* slot[7] */
    virtual void draw_to_viewport(const indicator_viewport& vp) = 0;                               /* slot[8] */
    virtual void draw_to_render_target();                                                          /* slot[9] */
    virtual bool is_draw_screenspace() const = 0;                                                  /* slot[10] */
    virtual void update(unsigned char pass) = 0;                                                   /* slot[11] */
    virtual void update() = 0;                                                                     /* slot[12] */
    virtual void control() = 0;                                                                    /* slot[13] */
    virtual void start(unsigned int stage);                                                        /* slot[14] */
    virtual void SetCommand(int command, float value);                                             /* slot[15] */
    virtual void OnCockpitEvent(const ed::string& event, const HeapVector<Graphics::DynamicParam>& params); /* slot[16] */
    avDevice* get_controller();
};

using ElementControllerFn = void (*)(Element*, ccDrawable*, const HeapVector<Graphics::DynamicParam>&);
using ElementControllersMap = std::unordered_map<
    ed::string,
    ElementControllerFn,
    std::hash<ed::string>,
    std::equal_to<ed::string>,
    ed::allocator<std::pair<const ed::string, ElementControllerFn>>>;

using ElementLambdaFn = std::function<void(Element*, HeapVector<Graphics::DynamicParam>&)>;
using ElementLambdasMap = std::unordered_map<
    ed::string,
    ElementLambdaFn,
    std::hash<ed::string>,
    std::equal_to<ed::string>,
    ed::allocator<std::pair<const ed::string, ElementLambdaFn>>>;

class __declspec(dllimport) ccIndicator : public ccDrawable, public avLuaRegistrable {
protected:
    unsigned char ccIndicator_storage_[0x670 - sizeof(ccDrawable) - sizeof(avLuaRegistrable)]{};
public:
    ccIndicator();
    ~ccIndicator() override;                                                                       /* slot[1] */
    void initialize(avDevice* controller, unsigned char id, const ed::string& script) override;    /* slot[2] */
    void post_initialize() override;                                                               /* slot[3] */
    void release() override;                                                                       /* slot[4] */
    void draw(unsigned char pass) override;                                                        /* slot[5] */
    void draw() override;                                                                          /* slot[6] */
    void draw_screenspace(bool flag) override;                                                     /* slot[7] */
    void draw_to_viewport(const indicator_viewport& vp) override;                                  /* slot[8] */
    bool is_draw_screenspace() const override;                                                     /* slot[10] */
    void update(unsigned char pass) override;                                                      /* slot[11] */
    void update() override;                                                                        /* slot[12] */
    void control() override;                                                                       /* slot[13] */
    virtual void push_purpose(int purpose);                                                        /* slot[17] */
    virtual void pop_purpose();                                                                    /* slot[18] */
    virtual void remove_purpose(int purpose);                                                      /* slot[19] */
    virtual void set_geometry(const indicator_geometry& geom);                                     /* slot[20] */
    virtual const Graphics::Camera& get_camera();                                                  /* slot[21] */
    virtual osg::Vec3d get_camera_point();                                                         /* slot[22] (sret in RDX!) */
    virtual TVScreenCondition get_screen_condition();                                              /* slot[23] */
    virtual void get_screen_params(HeapVector<Graphics::DynamicParam>& out_params);                /* slot[24] */
    virtual bool get_render_target_always() const;                                                 /* slot[25] */
    virtual void draw_temporal_set(Element* elem, unsigned int set_id, unsigned char pass);        /* slot[26] */
    virtual int getType() const;                                                                   /* slot[27] */
    virtual const ElementControllersMap& get_elements_controllers() const;                         /* slot[28] */
    virtual ElementControllersMap& get_elements_controllers_ref();                                 /* slot[29] */
    virtual const ElementLambdasMap& get_elements_controllers_lambdas() const;                     /* slot[30] */
    virtual ElementLambdasMap& get_elements_controllers_lambdas_ref();                             /* slot[31] */
    virtual const int get_render_target() const;                                                   /* slot[32] */
    virtual Element* get_element_on_current_page(const char* elem_name);                           /* slot[33] */
    virtual const wPosition3<float>& get_position(bool local) const;                               /* slot[34] */
    virtual const wPosition3<float>& get_initpos() const;                                          /* slot[35] */
protected:
    virtual void RegisterInScript(lua_State* L);                                                   /* slot[36] */
public:
    virtual void check_page(Device_Mode mode);                                                     /* slot[37] */
    virtual void create_elements_controllers_map();                                                /* slot[38] */
protected:
    virtual void initPages();                                                                      /* slot[39] */
    virtual void PrepareParser();                                                                  /* slot[40] */
    void l_register_functions(lua_State* L, int table_idx) override;                               /* +0x20 slot[0] */
};
static_assert(sizeof(ccIndicator) == 0x670, "cockpit::ccIndicator MUST be exactly 0x670 (1,648) bytes");

/*
 * Verified 48-byte (0x30) kneeboard raster chart record (avKneeboard::get_map()).
 */
struct kneeboard_map_page {
    double       scale;          /* +0x00: Half-width extent in meters */
    unsigned int chart_level;    /* +0x08: Raster chart scale tier (2..6) */
    unsigned int pad_0C;         /* +0x0C */
    double       rotation;       /* +0x10: Chart rotation in radians */
    double       center_x;       /* +0x18: World X (North, meters) */
    double       center_z;       /* +0x20: World Z (East, meters) */
    uint8_t      flags_tail[8];  /* +0x28..+0x2F: Once-only coverage check byte & padding */
};
static_assert(sizeof(kneeboard_map_page) == 0x30, "cockpit::kneeboard_map_page must be 48 bytes");

/*
 * CockpitBase.dll Voice/Audio Radio Classes (SDK_Perso avReceiver.h:191-243 & avBaseRadio.h:46-115).
 * ARCHITECTURAL NOTE: avCommunicator is strictly voice/Morse audio + PTT (IwoLA::sendVoiceCommTransmitter);
 * it NEVER receives or sends datalink_msg packets. Use wRadio.dll!wDatalinkCommunicator for tactical datalinks.
 */
class avReceiver {
public:
    virtual bool isSignalReceived() const;
protected:
    DCS_DLLIMPORT virtual void updateMessage(const ed::Ptr<::wMessage, ed::DefaultDeleter>& message);
};

class avCommunicator : public avReceiver {
protected:
    /* Mangled: ?updateMessage@avCommunicator@cockpit@@MEAAXAEBV?$Ptr@VwMessage@@UDefaultDeleter@ed@@@ed@@@Z */
    DCS_DLLIMPORT void updateMessage(const ed::Ptr<::wMessage, ed::DefaultDeleter>& message) override;
    /* Mangled: ?sendNetMessage@avCommunicator@cockpit@@IEAAX_N@Z */
    DCS_DLLIMPORT void sendNetMessage(bool on);
};

class avBaseRadio {
public:
    virtual ~avBaseRadio();
    /* Mangled: ?getCommunicator@avBaseRadio@cockpit@@QEAAAEAVavCommunicator@2@XZ */
    DCS_DLLIMPORT avCommunicator& getCommunicator();
    /* Mangled: ?getCommunicator@avBaseRadio@cockpit@@QEBAAEBVavCommunicator@2@XZ */
    DCS_DLLIMPORT const avCommunicator& getCommunicator() const;
};

} // namespace cockpit

#pragma warning(pop)

/* ============================================================================
 * 6. Scene.dll VERIFIED CULLING STRUCT LAYOUTS (DCS World 2.9.x)
 * ============================================================================ */

namespace render {

struct PlaneEntry {
    double  n[3];   /* +0x00..+0x17 */
    double  d;      /* +0x18..+0x1F */
    int32_t pmask;  /* +0x20 */
    int32_t nmask;  /* +0x24 */
};
static_assert(sizeof(PlaneEntry) == 0x28, "PlaneEntry is 0x28 bytes");

struct PlaneBlock {
    PlaneEntry planes[10];         /* +0x000..+0x18F */
    uint8_t    extra_planes[0x18]; /* +0x190..+0x1A7 */
    int32_t    planeCount;         /* +0x1A8 */
    int32_t    planeExtraCount;    /* +0x1AC */
};
static_assert(sizeof(PlaneBlock) == 0x1B0, "PlaneBlock is 0x1B0 bytes");

struct ClippingVolume {
    PlaneBlock headPlanes;       /* +0x000..+0x1AF */
    uint8_t    pad_1B0[0x40];    /* +0x1B0..+0x1EF */
    double     distanceMax;      /* +0x1F0 */
    uint8_t    pad_1F8[0xC8];    /* +0x1F8..+0x2BF */
    PlaneBlock* exclPtr;         /* +0x2C0 */
    uint64_t   exclSize;         /* +0x2C8 */
    uint64_t   exclCapacity;     /* +0x2D0 */
    PlaneBlock exclInline[2];    /* +0x2D8..+0x637 */
};
static_assert(sizeof(ClippingVolume) == 0x638, "render::ClippingVolume must be 0x638 bytes");

struct CollectionInfo {
    uint16_t        shadingModel;    /* +0x000: 0 = main color pass */
    uint16_t        pad_002[3];
    ClippingVolume* clipVolume;      /* +0x008 */
    uint8_t         pad_010[0x188];
    osg::Matrixf    viewProj;        /* +0x198..+0x1D7: camera-relative viewProj */
    uint8_t         pad_1D8[0x4B8];
    uint32_t        viewportTagId;   /* +0x690 */
    uint8_t         pad_694[0x3C];
    void*           auxCallback;     /* +0x6D0 */
};
static_assert(sizeof(CollectionInfo) == 0x6D8, "render::CollectionInfo must be 0x6D8 bytes");

} // namespace render

/* ============================================================================
 * 7. RUNTIME SYMBOL, RTTI VTABLE & PE IAT UTILITIES
 * ============================================================================ */

namespace dcs {

/* Pins the current mod DLL in memory so Lua GC / package.loadlib unload cannot
 * unmap active renderer, audio, or vtable callbacks across mission restarts. */
inline void pinCurrentModule(const void* address_inside_this_dll) noexcept {
    HMODULE self = nullptr;
    GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
        reinterpret_cast<LPCWSTR>(address_inside_this_dll),
        &self);
}

template <typename FnPtr>
inline bool resolveSymbol(const wchar_t* dll_name, const char* exact_mangled_name, FnPtr& out) noexcept {
    HMODULE h = GetModuleHandleW(dll_name);
    if (!h) { out = nullptr; return false; }
    out = reinterpret_cast<FnPtr>(GetProcAddress(h, exact_mangled_name));
    return out != nullptr;
}

/* Safely swaps a single 8-byte function pointer in a target module's PE Import Address Table. */
inline bool patchModuleIat(HMODULE consumer_module, const char* target_export_name, const void* detour_fn, void** out_original) noexcept {
    if (!consumer_module || !target_export_name || !detour_fn) return false;
    const auto* base = reinterpret_cast<const uint8_t*>(consumer_module);
    const auto* dos  = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    const auto* nt   = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
    const auto& dir  = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return false;

    for (auto* desc = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress);
         desc->Name != 0; ++desc) {
        if (!desc->OriginalFirstThunk || !desc->FirstThunk) continue;
        auto* ilt = reinterpret_cast<const IMAGE_THUNK_DATA64*>(base + desc->OriginalFirstThunk);
        auto* iat = reinterpret_cast<IMAGE_THUNK_DATA64*>(const_cast<uint8_t*>(base) + desc->FirstThunk);
        for (; ilt->u1.AddressOfData != 0; ++ilt, ++iat) {
            if (IMAGE_SNAP_BY_ORDINAL64(ilt->u1.Ordinal)) continue;
            const auto* ibn = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + ilt->u1.AddressOfData);
            if (std::strcmp(ibn->Name, target_export_name) == 0) {
                DWORD old_prot = 0;
                if (!VirtualProtect(&iat->u1.Function, sizeof(void*), PAGE_READWRITE, &old_prot))
                    return false;
                if (out_original) *out_original = reinterpret_cast<void*>(iat->u1.Function);
                InterlockedExchangePointer(reinterpret_cast<PVOID*>(&iat->u1.Function), const_cast<void*>(detour_fn));
                VirtualProtect(&iat->u1.Function, sizeof(void*), old_prot, &old_prot);
                return true;
            }
        }
    }
    return false;
}

/*
 * Safely schedules a WorldGeneral.dll!woSpot* (laser/IR spot) for engine deletion.
 * CRITICAL BINARY LAYOUT (verified @ MiG-29A vz_overlay.dll 0xB437):
 *   woSpot inherits viObject at +0x00 and Suicide at secondary offset +0x118 (280 bytes).
 *   Passing raw woSpot* (+0x00) to wSimCalendar::registerToKill(Suicide*) WILL CRASH DCS!
 *   This helper verifies +0x118 (and scans 0x00..0x280 if shifted by a patch) against
 *   WorldGeneral.dll!??_7woSpot@@6BSuicide@@@ before calling registerToKill.
 */
inline bool destroyLaserSpot(void* wo_spot) noexcept {
    if (!wo_spot) return false;
    HMODULE hWorldGen = GetModuleHandleW(L"WorldGeneral.dll");
    if (!hWorldGen) return false;
    const void* suicide_vftable = reinterpret_cast<const void*>(
        GetProcAddress(hWorldGen, "??_7woSpot@@6BSuicide@@@"));
    using RegKillFn = void (*)(void* suicide_subobj);
    auto reg_kill = reinterpret_cast<RegKillFn>(
        GetProcAddress(hWorldGen, "?registerToKill@wSimCalendar@@SAXPEAVSuicide@@@Z"));
    if (!reg_kill) return false;

    auto* bytes = static_cast<uint8_t*>(wo_spot);
    if (suicide_vftable) {
        if (*reinterpret_cast<const void* const*>(bytes + 0x118) == suicide_vftable) {
            reg_kill(bytes + 0x118);
            return true;
        }
        for (size_t off = 0; off <= 0x280; off += sizeof(void*)) {
            if (*reinterpret_cast<const void* const*>(bytes + off) == suicide_vftable) {
                reg_kill(bytes + off);
                return true;
            }
        }
        return false;
    }
    /* Fallback to verified DCS 2.9.x secondary-base offset if vftable symbol unavailable */
    reg_kill(bytes + 0x118);
    return true;
}

} // namespace dcs

/* ============================================================================
 * 8. TACTICAL DATALINK (wRadio.dll Link-16 / TNDL / SADL / EPLRS / IDM),
 *    A-10C SADL (Cockpit_A10C.dll), IFF (WorldGeneral.dll), DTC & WEAPON DATALINK ABI
 * ============================================================================ */

class MovingObject;
class viObject;
class IwTransiver;
class wRadioAntenna;
class LinkHost;
struct DatalinkState;
class DTC_Interface;
class IwWorldIFF;
enum wModulation : int;

/* Forward declarations for AIM-120D / guided-weapon mid-course datalink (WeaponBlocks.dll).
 * CRITICAL MANGLING NOTE: Mangled as 'struct' ('U') in ?setTargetingData@wINS_Strapdown@@IEAAXPEAU?$TargetingDataMessage@$02N@INS@@@Z */
namespace INS {
template <int N, typename T> struct TargetingDataMessage;
template <int N, typename T> struct AlignmentDataMessage;
} // namespace INS

/* Verified 24-byte intrusive smart link (edCore.dll LinkBase / cPointerTemplate<MovingObject>).
 * Sources: Ethanw05/DCS-F22 NativeDatalink.cpp:194-195,342-350; pschiel/opsdcs link16.cpp:59,218-220.
 * Initialize via edCore.dll!??0LinkBase@@QEAA@XZ and bind via ?Set@LinkBase@@IEAAXPEAVLinkHost@@@Z
 * passing reinterpret_cast<LinkHost*>(reinterpret_cast<std::byte*>(moving_object) + 0x100). */
template <typename T>
class cPointerTemplate {
public:
    std::byte _storage[0x18]{};
};
static_assert(sizeof(cPointerTemplate<MovingObject>) == 0x18, "cPointerTemplate<T> must be 24 (0x18) bytes");

/* Verified logical broadcast channel bitmask (SDK_Perso wradio/Main/Include/Comm/wCommNetFlags.h:5-25).
 * Stock SADL & Link-16 terminals use COMM_NET_FLAG_DATALINK (0x400). Custom high-rate avionics protocols
 * (e.g., Falcon-BMS-style VHF/UHF IDM bursts or RF IFF interrogations) can allocate unused upper bits
 * such as (1u << 16) or (1u << 17) on a dedicated wDatalinkCommunicator to get real DCS RF propagation
 * without entering stock F-16C / F/A-18C / AWACS 100-entry message queues! */
enum wCommNetFlag : std::uint32_t {
    COMM_NET_FLAG_NULL                  = 0,
    COMM_NET_FLAG_PLAYER_FLIGHT         = 1u << 0,
    COMM_NET_FLAG_AWACS                 = 1u << 1,
    COMM_NET_FLAG_TANKER                = 1u << 2,
    COMM_NET_FLAG_JTAC                  = 1u << 3,
    COMM_NET_FLAG_ATC                   = 1u << 4,
    COMM_NET_FLAG_ALLIED_FLIGHTS        = 1u << 5,
    COMM_NET_FLAG_GROUND_CREW_TELEPHONE = 1u << 6,
    COMM_NET_FLAG_GROUND_CREW_DIRECT    = 1u << 7,
    COMM_NET_FLAG_BEACONS               = 1u << 8,
    COMM_NET_FLAG_BROADCAST             = 1u << 9,
    COMM_NET_FLAG_DATALINK              = 1u << 10, /* 0x400: all stock SADL & Link-16 traffic */
    COMM_NET_VOIP                       = 1u << 11, /* 0x800 */
};
using wCommNetFlags = std::uint32_t;

/* Verified DCS 2.9 datalink terminal type enum (wDatalinkCommunicatorCmn::getDL_type()) */
enum DatalinkTypes : int {
    DATALINK_TYPE_SADL   = 1, /* 422.75 MHz, 20 kHz BW, AM (EPLRS / A-10C SADL) */
    DATALINK_TYPE_LINK16 = 2, /* 1092.5 MHz, 3 MHz BW, 100 W, 2.5e-6 V/m, AM (MIDS / Link-16 / TNDL) */
    DATALINK_TYPE_IDM    = 4, /* AH64D.dll Longbow Apache Improved Data Modem ("AFAPD,...") */

    Datalink_SADL        = DATALINK_TYPE_SADL,
    Datalink_Link16      = DATALINK_TYPE_LINK16,
    Datalink_IDM         = DATALINK_TYPE_IDM,
};

/* Verified SADL / TADIL-J track enumerations (SDK_Perso wSADL_parser.h:13-43) */
enum DL_identity_ : int {
    DL_IDENT_UNK        = 0,
    DL_IDENT_PEND       = 1,
    DL_IDENT_ASSUM_FRND = 2,
    DL_IDENT_FRND       = 3,
    DL_IDENT_NEUT       = 4,
    DL_IDENT_SUSP       = 5,
    DL_IDENT_HOST       = 6,
};

enum DL_platform_ : int {
    DL_PLAT_UNK     = 0,
    DL_PLAT_FIGHTER = 1,
    DL_PLAT_ATTACK  = 2,
    DL_PLAT_BOMBER  = 3,
    DL_PLAT_ADART   = 4,
    DL_PLAT_SAM     = 5,
    DL_PLAT_TANK    = 6,
    DL_PLAT_TROOP   = 7,
    DL_PLAT_LNDMARK = 8,
    DL_PLAT_SHIP    = 9,
};

enum DL_environment_ : int {
    DL_ENV_UNK  = 0,
    DL_ENV_AIR  = 1,
    DL_ENV_LAND = 2,
    DL_ENV_SURF = 3,
};

/*
 * struct datalink_msg — Exact sizeof == 0xA0 (160 bytes), alignof == 8.
 * Mangled tag: Udatalink_msg@@
 * Primary sources:
 *   - SDK_Perso/include/worldgeneral/Include/IwDatalinkTerminal.h:9-39
 *   - Ethanw05/DCS-F22 EFM/source/NativeDatalink.cpp:277-288,365-372
 *   - pschiel/opsdcs Mods/aircraft/flying-carpet/EFM/src/cockpit/link16.cpp:64-65,299-312
 *   - CSQN armatak-dcs-gateway src/l16.cpp:43,64-68,217-225
 */
struct alignas(8) datalink_msg {
    /* +0x00 (4B): World ObjectID of sender (Registered::ID() at MovingObject + 0x1C) */
    ObjectID   senderID{0};

    /* +0x04..+0x74 (113B): Legacy SDK_Perso geometric fields (receiverID, targetID, dVector pos,
     * char msg_type, int param1, int param2, 64B wPosition3<float> orientation, bool orientation_known).
     * Kept as opaque padding because modern text datalinks only read/serialize senderID, is_text_info, and message. */
    std::byte  _unknown_0x04[0x71]{};

    /* +0x75 (1B, decimal 117): MUST be true (1) for Link-16, SADL, EPLRS, AH-64D IDM, and custom text payloads! */
    bool       is_text_info{false};

    /* +0x76..+0x77 (2B): 8-byte alignment padding before ed::string */
    std::byte  _pad_0x76[0x02]{};

    /* +0x78..+0x97 (32B, decimal 120..151): Internal ASCII CSV datalink message string */
    ed::string message{};

    /* +0x98..+0x9F (8B, decimal 152..159): SDK_Perso IwDatalinkTerminal.h:38 declares `bool localOnly` at +0x98.
     * Note: AH64D.dll's IDM receive_msg also checks the trailing uint32_t at +0x9C as a recipient net_mask (bit 0 = 1). */
    std::byte  _unknown_0x98[0x08]{};
};

#pragma warning(push)
#pragma warning(disable : 4197 4644)
static_assert(sizeof(datalink_msg) == 0xA0, "datalink_msg MUST be 160 (0xA0) bytes");
static_assert(alignof(datalink_msg) == 8, "datalink_msg MUST be 8-byte aligned");
static_assert(offsetof(datalink_msg, senderID) == 0x00, "datalink_msg::senderID must be at +0x00");
static_assert(offsetof(datalink_msg, is_text_info) == 0x75, "datalink_msg::is_text_info must be at +0x75");
static_assert(offsetof(datalink_msg, message) == 0x78, "datalink_msg::message must be at +0x78");

using datalink_msgs_queue = ed::list<datalink_msg>;
static_assert(sizeof(ed::list_node<datalink_msg>) == 0xB0, "datalink_msgs_queue list node must be 176 (0xB0) bytes");
static_assert(offsetof(ed::list_node<datalink_msg>, value) == 0x10, "datalink_msgs_queue node value must be at +0x10");
static_assert(sizeof(datalink_msgs_queue) == 0x10, "datalink_msgs_queue header must be 16 (0x10) bytes");
#pragma warning(pop)

/* Bidirectional Mail::Stream serializer/deserializer (wRadio.dll!??5@YAAEAVStream@Mail@@AEAV01@AEAUdatalink_msg@@@Z) */
DCS_DLLIMPORT Mail::Stream& operator>>(Mail::Stream& stream, datalink_msg& msg);

/* ============================================================================
 * wMessage, wMessageDatalink, wCommunicator, IwDatalinkTerminal & wDatalinkCommunicator (wRadio.dll)
 * ============================================================================ */

class wMessage {
public:
    class Object {
    public:
        using Callsign = int;
        ed::string                    name{};
        Callsign                      callsign{-1};
        cPointerTemplate<MovingObject> pUnit{};
    };
    class Sender : public Object {
    public:
        unsigned int voice{0};
    };
    virtual ~wMessage();
};

class wMessageDatalink : public wMessage {
public:
    /* Mangled: ??0wMessageDatalink@@QEAA@AEBVSender@wMessage@@AEBUdatalink_msg@@@Z */
    DCS_DLLIMPORT wMessageDatalink(const wMessage::Sender& senderIn, const datalink_msg& msg);
    /* Mangled: ??0wMessageDatalink@@QEAA@AEBVSender@wMessage@@$$QEAUdatalink_msg@@@Z */
    DCS_DLLIMPORT wMessageDatalink(const wMessage::Sender& senderIn, datalink_msg&& msg);
    ~wMessageDatalink() override;
};

class wCommunicator : public wMessage::Sender {
public:
    virtual ~wCommunicator();
    /* Mangled: ?getById@wCommunicator@@SAPEAV1@I@Z — Parameter is world ObjectID (MovingObject + 0x1C)! */
    DCS_DLLIMPORT static wCommunicator* getById(ObjectID objectID);
    /* Mangled: ?getTransiver@wCommunicator@@QEBAPEAVIwTransiver@@H@Z */
    DCS_DLLIMPORT IwTransiver* getTransiver(int index) const;
    /* Mangled: ?setDefaultTransceiversBits@wCommunicator@@UEAAXAEBV?$bitset@$0CA@@std@@@Z */
    DCS_DLLIMPORT virtual void setDefaultTransceiversBits(const std::bitset<32>& bits);
};

class IwDatalinkTerminal {
public:
    virtual ~IwDatalinkTerminal() = default; /* vftable slot 0 */
    /* Bind wRadio.dll exports by mangled symbol rather than calling vtable slots > 0 by index */
    virtual void send_msg(const datalink_msg& msg) = 0;
    virtual void receive_msg(const datalink_msg& msg) = 0;
    virtual datalink_msgs_queue& get_msgs_gueue() = 0; /* Note ED's spelling: "gueue" */
    virtual void getNetState(DatalinkState&) const {}
};

/* Optional multiplayer transceiver status helper — Verified DCS 2.9 sizeof == 0x28 (40 bytes) */
class alignas(8) DlinkNetSendTransiverStatusCmn {
public:
    /* Mangled: ??0DlinkNetSendTransiverStatusCmn@@QEAA@W4DatalinkTypes@@V?$cPointerTemplate@VMovingObject@@@@@Z */
    DCS_DLLIMPORT DlinkNetSendTransiverStatusCmn(DatalinkTypes type, cPointerTemplate<MovingObject> unit);
    virtual ~DlinkNetSendTransiverStatusCmn();
    std::byte _unknown_0x08[0x20]{};
};
static_assert(sizeof(DlinkNetSendTransiverStatusCmn) == 0x28, "DlinkNetSendTransiverStatusCmn must be 40 (0x28) bytes");

/* Verified DCS 2.9 wDatalinkCommunicator — Exact sizeof == 0x340 (832 bytes), 16-byte aligned.
 * Note: Paired wTransiverOwner allocation size is 0x2B8 (696 bytes, 16-byte aligned). */
class alignas(16) wDatalinkCommunicator : public IwDatalinkTerminal {
public:
    static constexpr std::size_t kTransiverOwnerSize = 0x2B8;

    class NetSendTransiverStatus {
    public:
        virtual ~NetSendTransiverStatus() = default;
        virtual void send() = 0;
    };

    /* Mangled: ??0wDatalinkCommunicator@@QEAA@V?$cPointerTemplate@VMovingObject@@@@IIPEAVIwTransiver@@W4DatalinkTypes@@PEAVNetSendTransiverStatus@0@@Z */
    DCS_DLLIMPORT wDatalinkCommunicator(
        cPointerTemplate<MovingObject> unit,
        unsigned int                   transmitFlags,
        unsigned int                   receiveFlags,
        IwTransiver*                   transiver,
        DatalinkTypes                  type,
        NetSendTransiverStatus*        netSendTransiverStatus = nullptr);

    /* Mangled: ??1wDatalinkCommunicator@@UEAA@XZ */
    DCS_DLLIMPORT ~wDatalinkCommunicator() override;
    /* Mangled: ?send_msg@wDatalinkCommunicator@@UEAAXAEBUdatalink_msg@@@Z */
    DCS_DLLIMPORT void send_msg(const datalink_msg& msg) override;
    /* Mangled: ?send_msg@wDatalinkCommunicator@@UEAAX$$QEAUdatalink_msg@@@Z */
    DCS_DLLIMPORT virtual void send_msg(datalink_msg&& msg);
    /* Mangled: ?receive_msg@wDatalinkCommunicator@@UEAAXAEBUdatalink_msg@@@Z */
    DCS_DLLIMPORT void receive_msg(const datalink_msg& msg) override;
    /* Mangled: ?get_msgs_gueue@wDatalinkCommunicator@@UEAAAEAV?$list@Udatalink_msg@@V?$allocator@Udatalink_msg@@@ed@@@ed@@XZ */
    DCS_DLLIMPORT datalink_msgs_queue& get_msgs_gueue() override;

    void getNetState(DatalinkState&) const override {}

    /* Mangled: ?getCommunicator@wDatalinkCommunicator@@UEAAAEAVwCommunicator@@XZ */
    DCS_DLLIMPORT virtual wCommunicator& getCommunicator();
    /* Mangled: ?setEnabledReceiverBits@wDatalinkCommunicator@@UEAAXAEBV?$bitset@$0CA@@std@@@Z */
    DCS_DLLIMPORT virtual void setEnabledReceiverBits(const std::bitset<32>& bits);

    std::byte           _unknown_0x008[0x2E8]{}; /* +0x008..+0x2EF: IwDatalinkTerminal & embedded Communicator */
    datalink_msgs_queue msgs_queue_{};           /* +0x2F0..+0x2FF: Verified 100-entry bounded message queue */
    std::byte           _unknown_0x300[0x040]{}; /* +0x300..+0x33F: IwTransiver* & trailing DCS 2.9 fields */
};
static_assert(sizeof(wDatalinkCommunicator) == 0x340, "wDatalinkCommunicator MUST be 832 (0x340) bytes");

class wCommMail {
public:
    /* Mangled: ?sendDlnkMessage@wCommMail@@SAXIEAEBUdatalink_msg@@H@Z
     * Note: Prefer wDatalinkCommunicator::send_msg(msg) for normal SP/MP aircraft datalink transmission. */
    DCS_DLLIMPORT static void sendDlnkMessage(
        unsigned int        unitObjectId,
        unsigned char       datalinkTypeSlot,
        const datalink_msg& msg,
        int                 destHostId);
};

/* ============================================================================
 * TADIL_J Native Link-16 Binary Codec & Verified 96-Byte Structs (wRadio.dll)
 * Verified from Ethanw05/DCS-F22 Link16Message.h & NativeDatalink.cpp:186-199,289-303
 * ============================================================================ */
namespace TADIL_J {

enum ExtensionMessage : int;
enum DataElement : int;

struct Kinematics {
    double        altitude_ft{};
    double        latitude_deg{};
    double        longitude_deg{};
    double        course_deg{};
    double        speed_knots{};
    ObjectID      object_id{};   /* +0x28 (40) */
    std::uint32_t padding{};
};
static_assert(sizeof(Kinematics) == 48 && offsetof(Kinematics, object_id) == 40, "TADIL_J::Kinematics layout mismatch");

struct DataAirTrack {
    Kinematics motion{};
    std::byte  trailing[48]{};
};
static_assert(sizeof(DataAirTrack) == 96, "TADIL_J::DataAirTrack must be 96 bytes");

struct DataAirPPLI {
    Kinematics    motion{};           /* +0x00..+0x2F (48B) */
    std::uint64_t callsign_length{3}; /* +0x30 (8B) */
    char          callsign[8]{};      /* +0x38 (8B) */
    char          callsign_number{};  /* +0x40 (1B) */
    char          padding[7]{};       /* +0x41..+0x47 */
    std::uint64_t field139{};         /* +0x48 (8B) */
    bool          field6{};           /* +0x50 (1B) */
    char          padding2[7]{};      /* +0x51..+0x57 */
    std::uint64_t track_number{};     /* +0x58 (8B) */
};
static_assert(sizeof(DataAirPPLI) == 96 && offsetof(DataAirPPLI, callsign) == 56, "DataAirPPLI layout mismatch");
static_assert(offsetof(DataAirPPLI, callsign_number) == 64 && offsetof(DataAirPPLI, field139) == 72, "DataAirPPLI offset mismatch");
static_assert(offsetof(DataAirPPLI, field6) == 80 && offsetof(DataAirPPLI, track_number) == 88, "DataAirPPLI tail mismatch");

class msgParser {
public:
    using DataElement = ::TADIL_J::DataElement;
    /* Mangled: ?parse@msgParser@TADIL_J@@SA_NAEBV?$basic_string@D@ed@@@Z */
    DCS_DLLIMPORT static bool parse(const ed::string& csv_msg);
    /* Mangled: ?getInt@msgParser@TADIL_J@@SA?BHW4DataElement@2@@Z (pass DataElement(1) for message kind: 16/23/60/91) */
    DCS_DLLIMPORT static const int getInt(::TADIL_J::DataElement elem);
};

class msgPacker {
public:
    using DataAirPPLI = ::TADIL_J::DataAirPPLI;

    /* Mangled: ?packAirPPLI@msgPacker@TADIL_J@@SAHAEBUDataAirPPLI@2@AEAV?$basic_string@D@ed@@@Z */
    DCS_DLLIMPORT static int packAirPPLI(const ::TADIL_J::DataAirPPLI& ppli, ed::string& out_csv);
    /* Mangled: ?unpackAirPPLI@msgPacker@TADIL_J@@SAHAEAUDataAirPPLI@2@@Z */
    DCS_DLLIMPORT static int unpackAirPPLI(::TADIL_J::DataAirPPLI& out_ppli);
    /* Mangled: ?unpackAirTrack@msgPacker@TADIL_J@@SAHAEAUDataAirTrack@2@@Z */
    DCS_DLLIMPORT static int unpackAirTrack(::TADIL_J::DataAirTrack& out_track);
    /* Mangled: ?unpackFreeText@msgPacker@TADIL_J@@SAHAEAV?$basic_string@D@ed@@@Z */
    DCS_DLLIMPORT static int unpackFreeText(ed::string& out_text);
};

/* Mangled: ?parseExtensionMessage@TADIL_J@@YA?AW4ExtensionMessage@1@AEBV?$basic_string@D@ed@@AEAV34@@Z */
DCS_DLLIMPORT ExtensionMessage parseExtensionMessage(const ed::string& free_text, ed::string& out_body);
/* Mangled: ?extract_FighterToFighterAirTrack@TADIL_J@@YAXAEBV?$basic_string@D@ed@@AEAUDataAirTrack@1@@Z
 * WARNING: Has no parse-error return; validate 11 comma-separated finite numbers before calling! */
DCS_DLLIMPORT void extract_FighterToFighterAirTrack(const ed::string& body_csv_11_nums, DataAirTrack& out_track);

} // namespace TADIL_J

namespace dcs::datalink {

/* Populates the verified AH-64D IDM ("AFAPD") envelope header required by AH64D.dll::receive_msg */
inline void initIdmHeader(datalink_msg& msg, uint32_t net_mask = 1u, ObjectID sender_id = 0x01005A01u) noexcept {
    msg.senderID = sender_id;
    std::memset(msg._unknown_0x04, 0, sizeof(msg._unknown_0x04));
    /* Set 4x4 float identity diagonal inside legacy orientation block (verified in CSQN Apache IDM captures) */
    const float one = 1.0f;
    std::memcpy(msg._unknown_0x04 + (0x30 - 0x04), &one, sizeof(float));
    std::memcpy(msg._unknown_0x04 + (0x44 - 0x04), &one, sizeof(float));
    std::memcpy(msg._unknown_0x04 + (0x58 - 0x04), &one, sizeof(float));
    std::memcpy(msg._unknown_0x04 + (0x6C - 0x04), &one, sizeof(float));
    msg.is_text_info = true; /* +0x75: mandatory text-payload flag */
    std::memset(msg._pad_0x76, 0, sizeof(msg._pad_0x76));
    std::memset(msg._unknown_0x98, 0, sizeof(msg._unknown_0x98));
    std::memcpy(msg._unknown_0x98 + 4, &net_mask, sizeof(uint32_t)); /* +0x9C: recipient net bitmask */
}

/* Returns the DLL filename (e.g. "FA18C.dll", "F16C.dll", "AH64D.dll", "DCS.exe") owning an object's vftable.
 * Essential when hooking wDatalinkCommunicator::send_msg so AI AWACS/wingmen (vftable in DCS.exe)
 * do not overwrite the player's ownship cockpit communicator pointer! */
inline const char* getVtableModuleName(const void* polymorphic_obj, char* out_buf, size_t buf_cap) noexcept {
    if (!out_buf || buf_cap == 0) return "";
    out_buf[0] = '\0';
    if (!polymorphic_obj) return out_buf;
    const void* vptr = *reinterpret_cast<const void* const*>(polymorphic_obj);
    HMODULE mod = nullptr;
    if (!vptr || !GetModuleHandleExA(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCSTR>(vptr),
            &mod)) {
        return out_buf;
    }
    char full_path[MAX_PATH]{};
    if (!GetModuleFileNameA(mod, full_path, MAX_PATH)) return out_buf;
    const char* base = std::strrchr(full_path, '\\');
    base = base ? (base + 1) : full_path;
    size_t len = std::strlen(base);
    if (len >= buf_cap) len = buf_cap - 1;
    std::memcpy(out_buf, base, len);
    out_buf[len] = '\0';
    return out_buf;
}

/* Queries wDatalinkCommunicatorCmn::getDL_type() (1 = SADL, 2 = Link-16 / TNDL, 4 = AH-64D IDM) */
inline int getCommunicatorType(const void* comm) noexcept {
    if (!comm) return -1;
    using GetTypeFn = int (__fastcall*)(const void*);
    GetTypeFn fn = nullptr;
    if (!dcs::resolveSymbol(L"wRadio.dll", "?getDL_type@wDatalinkCommunicatorCmn@@QEBA?AW4DatalinkTypes@@XZ", fn))
        return -1;
    return fn(comm);
}

/* Injects a datalink_msg directly into an aircraft's wDatalinkCommunicator receive queue */
inline bool injectCommunicatorMessage(void* comm, const datalink_msg& msg) noexcept {
    if (!comm) return false;
    using RecvFn = void (__fastcall*)(void*, const datalink_msg&);
    RecvFn fn = nullptr;
    if (!dcs::resolveSymbol(L"wRadio.dll", "?receive_msg@wDatalinkCommunicator@@UEAAXAEBUdatalink_msg@@@Z", fn))
        return false;
    fn(comm, msg);
    return true;
}

/* Actively transmits a datalink_msg via wCommMail::sendDlnkMessage (prefer wDatalinkCommunicator::send_msg when owning a terminal) */
inline bool broadcastDatalinkMail(unsigned int target_id, unsigned char channel, const datalink_msg& msg, int dest_host_id = 0) noexcept {
    using SendMailFn = void (__fastcall*)(unsigned int, unsigned char, const datalink_msg&, int);
    SendMailFn fn = nullptr;
    if (!dcs::resolveSymbol(L"wRadio.dll", "?sendDlnkMessage@wCommMail@@SAXIEAEBUdatalink_msg@@H@Z", fn))
        return false;
    fn(target_id, channel, msg, dest_host_id);
    return true;
}

/* Acquires Inter.dll's native Data Transfer Cartridge interface singleton (DTC_Interface*) */
inline DTC_Interface* getDtcInterface() noexcept {
    using GetDtcFn = DTC_Interface* (__fastcall*)();
    GetDtcFn fn = nullptr;
    if (!dcs::resolveSymbol(L"Inter.dll", "?getDTC_Interface@@YAPEAVDTC_Interface@@XZ", fn))
        return nullptr;
    return fn();
}

/* Acquires WorldGeneral.dll's native World IFF Service singleton (IwWorldIFF*) */
inline IwWorldIFF* getWorldIffService() noexcept {
    using GetIffFn = IwWorldIFF* (__fastcall*)();
    GetIffFn fn = nullptr;
    if (!dcs::resolveSymbol(L"WorldGeneral.dll", "?getInstance@IwWorldIFF@@SAPEAV1@XZ", fn))
        return nullptr;
    return fn();
}

} // namespace dcs::datalink

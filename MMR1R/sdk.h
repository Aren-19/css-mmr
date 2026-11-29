#pragma once

struct Vector { float x, y, z; };
struct QAngle { float x, y, z; };

class CUserCmd {
public:
    virtual ~CUserCmd() {};
    int     command_number;
    int     tick_count;
    QAngle  viewangles;
    float   forwardmove;
    float   sidemove;
    float   upmove;
    int     buttons;
    unsigned char impulse;
    int     weaponselect;
    int     weaponsubtype;
    int     random_seed;
    short   mousedx;
    short   mousedy;
    bool    hasbeenpredicted;
};

class RecvTable;

class RecvProp {
public:
    const char*  m_pVarName;
    int          m_RecvType;
    int          m_Flags;
    int          m_StringBufferSize;
    bool         m_bInsideArray;
    const void*  m_pExtraData;
    RecvProp*    m_pArrayProp;
    void*        m_ArrayLengthProxy;
    void*        m_ProxyFn;
    void*        m_DataTableProxyFn;
    RecvTable*   m_pDataTable;
    int          m_Offset;
    int          m_ElementStride;
    int          m_nElements;
    const char*  m_pParentArrayPropName;
};

class RecvTable {
public:
    RecvProp*    m_pProps;
    int          m_nProps;
    void*        m_pDecoder;
    const char*  m_pNetTableName;
    bool         m_bInitialized;
    bool         m_bInMainList;
};

class ClientClass {
public:
    void*        m_pCreateFn;
    void*        m_pCreateEventFn;
    const char*  m_pNetworkName;
    RecvTable*   m_pRecvTable;
    ClientClass* m_pNext;
    int          m_ClassID;
};

#define FL_ONGROUND (1 << 0)

struct __declspec(align(16)) VectorAligned {
    float x, y, z, w;
    VectorAligned() : x(0), y(0), z(0), w(0) {}
    void Set(float _x, float _y, float _z) { x = _x; y = _y; z = _z; w = 0.0f; }
};

struct __declspec(align(16)) Ray_t {
    VectorAligned m_Start;
    VectorAligned m_Delta;
    VectorAligned m_StartOffset;
    VectorAligned m_Extents;
    const void*   m_pWorldAxisTransform;
    bool          m_IsRay;
    bool          m_IsSwept;

    void Init(const Vector& start, const Vector& end) {
        m_Delta.Set(end.x - start.x, end.y - start.y, end.z - start.z);
        m_IsSwept = (m_Delta.x || m_Delta.y || m_Delta.z);
        m_Extents.Set(0.0f, 0.0f, 0.0f);
        m_pWorldAxisTransform = nullptr;
        m_IsRay = true;
        m_StartOffset.Set(0.0f, 0.0f, 0.0f);
        m_Start.Set(start.x, start.y, start.z);
    }
};

struct cplane_t { Vector normal; float dist; unsigned char type, signbits, pad[2]; };
struct csurface_t { const char* name; short surfaceProps; unsigned short flags; };

struct trace_t {
    Vector      startpos;
    Vector      endpos;
    cplane_t    plane;
    float       fraction;
    int         contents;
    unsigned short dispFlags;
    bool        allsolid;
    bool        startsolid;
    float       fractionleftsolid;
    csurface_t  surface;
    int         hitgroup;
    short       physicsbone;
    void*       m_pEnt;
    int         hitbox;
};

class ITraceFilter {
public:
    virtual bool ShouldHitEntity(void* pEntity, int contentsMask) = 0;
    virtual int  GetTraceType() const = 0;
};

class CTraceFilterWorldOnly : public ITraceFilter {
public:
    bool ShouldHitEntity(void*, int) override { return false; }
    int  GetTraceType() const override { return 1; }
};

#define MASK_PLAYERSOLID_BRUSHONLY 0x1400B

#define IN_JUMP         (1 << 1)
#define IN_DUCK         (1 << 2)
#define IN_FORWARD      (1 << 3)
#define IN_BACK         (1 << 4)
#define IN_MOVELEFT     (1 << 9)
#define IN_MOVERIGHT    (1 << 10)

#include "Game/LiveActor/ModelManager.hpp"
#include "Game/Animation/BckCtrl.hpp"
#include "Game/Animation/BpkPlayer.hpp"
#include "Game/Animation/BrkPlayer.hpp"
#include "Game/Animation/BtkPlayer.hpp"
#include "Game/Animation/BtpPlayer.hpp"
#include "Game/Animation/BvaPlayer.hpp"
#include "Game/Animation/XanimeCore.hpp"
#include "Game/Animation/XanimePlayer.hpp"
#include "Game/Animation/XanimeResource.hpp"
#include "Game/LiveActor/DisplayListMaker.hpp"
#include "Game/System/ResourceHolder.hpp"
#include "Game/Util/ModelUtil.hpp"
#include "Game/Util/MutexHolder.hpp"
#include "Game/Util/ObjUtil.hpp"
#include <JSystem/J3DGraphAnimator/J3DModel.hpp>
#include <cstdio>
#ifdef TARGET_PC
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <vector>
#endif

#ifdef TARGET_PC
extern "C" {
int port_perf_view_on(void);
void port_perf_view(int64_t ns);
int port_watch_on(void);
void port_watch_start(void* const* addrs, int num);
int port_watch_check(const char* where, const void* who);
}
namespace {
    // Time spent on what only a drawn picture needs (PETARI_PERFLOG).
    struct ViewTimer {
        int64_t start;
        ViewTimer() : start(port_perf_view_on() ? port_host_time_ns() : 0) {
        }
        ~ViewTimer() {
            if (start) {
                port_perf_view(port_host_time_ns() - start);
            }
        }
    };

    // Material display lists and view matrices are only read by a drawn
    // picture, and most updates draw none (GALAXY_FRAMESKIP).  While the game
    // thread animates (GameSystem::calcAnim) they are noted down in order,
    // with the view matrix of the moment, and done before the next picture.
    // A later note for the same model replaces an older one; the note of a
    // model that stopped animating since stays (its lists may never have been
    // written yet).
    // GALAXY_LAZYVIEW: 0 = all at once, as before; tests: 2 = only the lists
    // wait, 3 = only the matrices wait, 4 = both wait for the end of the
    // animation step, not for the picture.
    // What these lists hold lives outside the game's heaps: `new` on a game
    // thread takes the current heap, and the scene's is thrown away whole at
    // a scene change.  The views' storage, taken there, went on being written
    // to in the next scene (the star ball's display list records: crash).
    template < typename T >
    struct HostAlloc {
        typedef T value_type;
        HostAlloc() = default;
        template < typename U >
        HostAlloc(const HostAlloc< U >&) {
        }
        T* allocate(size_t num) {
            void* p = malloc(num * sizeof(T));
            if (p == nullptr) {
                abort();
            }
            return static_cast< T* >(p);
        }
        void deallocate(T* p, size_t) {
            free(p);
        }
        bool operator==(const HostAlloc&) const {
            return true;
        }
        bool operator!=(const HostAlloc&) const {
            return false;
        }
    };
    template < typename T >
    using HostVector = std::vector< T, HostAlloc< T > >;

    struct LateView {
        ModelManager* manager;
        bool isDL;
        u32 view;
    };
    struct ViewMtx {
        Mtx m;
    };
    struct LateList {
        HostVector< LateView > notes;
        HostVector< ViewMtx > views;

        void add(ModelManager* pManager, bool isDL, const void* pView) {
            if (views.empty() || memcmp(views.back().m, pView, sizeof(Mtx)) != 0) {
                ViewMtx v;
                memcpy(v.m, pView, sizeof(Mtx));
                views.push_back(v);
            }
            notes.push_back({pManager, isDL, (u32)views.size() - 1});
        }
        void clear() {
            notes.clear();
            views.clear();
        }
    };
    LateList sLate;
    thread_local bool sCollecting = false;
    thread_local bool sIsGameThread = false;

    int lateMode() {
        static const int mode = getenv("GALAXY_LAZYVIEW") ? atoi(getenv("GALAXY_LAZYVIEW")) : 1;
        return mode;
    }

    // GALAXY_CHECKDL=1 (test): are the display list buffers a material update
    // writes to still addresses in the game's memory?  Names each model where
    // they are not, once per place, and keeps off it.
    bool checkLists(ModelManager* pManager, const char* when, int place) {
        static const bool on = getenv("GALAXY_CHECKDL") && strcmp(getenv("GALAXY_CHECKDL"), "1") == 0;
        if (!on) {
            return true;
        }
        auto inMemory = [](const void* p, uintptr_t align) {
            uintptr_t a = (uintptr_t)p;
            return a >= 0x80000000u && a < 0xA0000000u && a % align == 0;
        };
        J3DModel* model = pManager->mDisplayListMaker != nullptr ? pManager->mDisplayListMaker->mModel : nullptr;
        if (model == nullptr) {
            return true;
        }
        const char* what = nullptr;
        const void* bad = nullptr;
        const J3DDisplayListObj* list = nullptr;
        J3DModelData* data = nullptr;
        int num = -1, i = 0;
        if (!inMemory(model, 4)) {
            what = "model", bad = model;
        } else if (data = model->getModelData(); !inMemory(data, 4)) {
            what = "model data", bad = data;
        } else {
            num = data->getMaterialNum();
        }
        for (; what == nullptr && i < num; i++) {
            J3DShapePacket* packet = model->getMatPacket(i)->mpInitShapePacket;
            if (!inMemory(packet, 4)) {
                what = "shape packet", bad = packet;
                break;
            }
            list = packet->getDisplayListObj();
            if (list == nullptr) {
                continue;
            }
            if (!inMemory(list, 4)) {
                what = "list", bad = list, list = nullptr;
                break;
            }
            for (void* buffer : list->mpDisplayList) {
                if (!inMemory(buffer, 4)) {
                    what = "buffer", bad = buffer;
                }
            }
            if (what != nullptr) {
                break;
            }
        }
        if (what == nullptr) {
            return true;
        }
        static HostVector< const void* > told[3];
        for (const void* m : told[place]) {
            if (m == model) {
                return false;
            }
        }
        if (told[place].size() < 60) {
            told[place].push_back(model);
            const ResourceHolder* res = pManager->mDisplayListMaker->mResHolder;
            OSReport("checkdl: %s: bad %s %p, material %d of %d, list %p (%p %p, size %u of %u), model %p, data %p, of %s\n", when, what, bad, i, num,
                     (const void*)list, list ? list->mpDisplayList[0] : nullptr, list ? list->mpDisplayList[1] : nullptr, list ? (unsigned)list->mSize : 0,
                     list ? (unsigned)list->mMaxSize : 0, (void*)model, (void*)data,
                     inMemory(res, 4) && inMemory(res->mModelResTable, 4) ? res->getModelName() : "?");
        }
        return false;
    }

    // GALAXY_WATCH=1 (test, platform/sp/sp_watch.cpp): after each step.
    void watchStep(const char* where, ModelManager* pManager) {
        if (port_watch_on() && port_watch_check(where, pManager)) {
            const ResourceHolder* res = pManager->mDisplayListMaker != nullptr ? pManager->mDisplayListMaker->mResHolder : nullptr;
            OSReport("watch: that step worked on %s, model %p\n", res != nullptr ? res->getModelName() : "?", (void*)pManager->getJ3DModel());
        }
    }

    void doLate(const LateView& rNote) {
        ViewTimer timer;
        watchStep("before a late step", rNote.manager);
        if (!rNote.isDL) {
            rNote.manager->getJ3DModel()->viewCalc();
        } else if (checkLists(rNote.manager, "late", 1)) {
            rNote.manager->updateDL(true);
        }
        watchStep(rNote.isDL ? "late lists" : "late matrices", rNote.manager);
    }

    // Before a model's material animation changes: what it still has to write
    // must be written with the old one.
    void settleLists(ModelManager* pManager) {
        if (!sIsGameThread) {
            return;
        }
        for (size_t i = 0; i < sLate.notes.size(); i++) {
            if (sLate.notes[i].manager == pManager && sLate.notes[i].isDL) {
                ViewMtx keep;
                memcpy(keep.m, j3dSys.mViewMtx, sizeof(Mtx));
                memcpy(j3dSys.mViewMtx, sLate.views[sLate.notes[i].view].m, sizeof(Mtx));
                doLate(sLate.notes[i]);
                memcpy(j3dSys.mViewMtx, keep.m, sizeof(Mtx));
                sLate.notes.erase(sLate.notes.begin() + i);
                return;
            }
        }
    }

    LateList sOlder;
}  // namespace

// Before a picture is drawn.
void port_view_flush() {
    if (sLate.notes.empty()) {
        return;
    }
    ViewMtx keep;
    memcpy(keep.m, j3dSys.mViewMtx, sizeof(Mtx));
    u32 view = ~0u;
    for (const LateView& e : sLate.notes) {
        if (e.view != view) {
            view = e.view;
            memcpy(j3dSys.mViewMtx, sLate.views[view].m, sizeof(Mtx));
        }
        doLate(e);
    }
    memcpy(j3dSys.mViewMtx, keep.m, sizeof(Mtx));
    sLate.clear();
}

// Game thread, around the animation step.  `late`: nothing may be noted down
// while the scene changes (its models can go before the next picture); what
// is left from the step before is done now, while they are all still there.
void port_view_collect_begin(bool late) {
    sIsGameThread = true;
    if (!late) {
        port_view_flush();
    }
    sOlder.clear();
    std::swap(sOlder, sLate);
    sCollecting = late && lateMode() != 0;
}

void port_view_collect_end() {
    if (sCollecting && !sOlder.notes.empty()) {
        // Keep the older notes that no new one replaces, before the new ones.
        HostVector< uintptr_t > renewed;
        renewed.reserve(sLate.notes.size());
        for (const LateView& e : sLate.notes) {
            renewed.push_back((uintptr_t)e.manager | (uintptr_t)e.isDL);
        }
        std::sort(renewed.begin(), renewed.end());
        LateList all;
        for (const LateView& e : sOlder.notes) {
            if (!std::binary_search(renewed.begin(), renewed.end(), (uintptr_t)e.manager | (uintptr_t)e.isDL)) {
                all.add(e.manager, e.isDL, sOlder.views[e.view].m);
            }
        }
        if (!all.notes.empty()) {
            for (const LateView& e : sLate.notes) {
                all.add(e.manager, e.isDL, sLate.views[e.view].m);
            }
            std::swap(sLate, all);
        }
    }
    sOlder.clear();
    sCollecting = false;
    if (lateMode() == 4) {
        port_view_flush();
    }
}

void port_view_calc(ModelManager* pManager, bool late) {
    if (sCollecting && late && lateMode() != 2) {
        sLate.add(pManager, false, j3dSys.mViewMtx);
    } else {
        pManager->calcView();
    }
    watchStep("view step", pManager);
}

// The lists of materials 2 to 5 (the star ball's damaged one is 3).
void port_watch_model(ModelManager* pManager) {
    if (!port_watch_on()) {
        return;
    }
    J3DModel* model = pManager->getJ3DModel();
    void* lists[4];
    int n = 0;
    for (int i = 2; i < 6 && i < model->getModelData()->getMaterialNum(); i++) {
        if (J3DDisplayListObj* list = model->getMatPacket(i)->mpInitShapePacket->getDisplayListObj()) {
            OSReport("watch: material %d, list %p (%p %p, size %u of %u)\n", i, (void*)list, list->mpDisplayList[0], list->mpDisplayList[1],
                     (unsigned)list->mSize, (unsigned)list->mMaxSize);
            lists[n++] = (void*)&list->mpDisplayList[0];
        }
    }
    port_watch_start(lists, n);
}

void port_view_anim(ModelManager* pManager, bool late) {
    watchStep("before an animation step", pManager);
    checkLists(pManager, "animation step", 0);
    if (sCollecting && late && lateMode() != 3) {
        pManager->calc();
        sLate.add(pManager, true, j3dSys.mViewMtx);
    } else {
        pManager->calcAnim();
    }
    watchStep("animation step", pManager);
}
#endif

ModelManager::ModelManager()
    : mBtkPlayer(), mBrkPlayer(), mBtpPlayer(), mBpkPlayer(), mBvaPlayer(), mXanimeResourceTable(), mXanimePlayer(), mModel(), mModelResourceHolder(),
      mDisplayListMaker() {
}

void ModelManager::update() {
    XanimePlayer* pXanimePlayer = mXanimePlayer;

    if (pXanimePlayer != nullptr) {
        pXanimePlayer->updateBeforeMovement();
        pXanimePlayer->updateAfterMovement();
    }

    if (mBtkPlayer != nullptr) {
        mBtkPlayer->update();
    }

    if (mBrkPlayer != nullptr) {
        mBrkPlayer->update();
    }

    if (mBtpPlayer != nullptr) {
        mBtpPlayer->update();
    }

    if (mBpkPlayer != nullptr) {
        mBpkPlayer->update();
    }

    if (mBvaPlayer != nullptr) {
        mBvaPlayer->update();
    }
}

void ModelManager::calcAnim() {
    calc();
#ifdef TARGET_PC
    ViewTimer timer;
#endif
    updateDL(true);
}

void ModelManager::calcView() {
#ifdef TARGET_PC
    ViewTimer timer;
#endif
    getJ3DModel()->viewCalc();
}

void ModelManager::entry() {
    getJ3DModel()->entry();
}

void ModelManager::newDifferedDLBuffer() {
    mDisplayListMaker->newDifferedDisplayList();
}

void ModelManager::updateDL(bool isDiffDL) {
    OSLockMutex(&MR::MutexHolder< 0 >::sMutex);

    bool isUpdateDL = mDisplayListMaker != nullptr && mDisplayListMaker->isValidDiff();

    if (isUpdateDL) {
        mDisplayListMaker->update();

        if (mBtkPlayer != nullptr) {
            mBtkPlayer->beginDiff();
        }

        if (mBrkPlayer != nullptr) {
            mBrkPlayer->beginDiff();
        }

        if (mBtpPlayer != nullptr) {
            mBtpPlayer->beginDiff();
        }

        if (mBpkPlayer != nullptr) {
            mBpkPlayer->beginDiff();
        }
    }

    getJ3DModel()->calcMaterial();

    if (isUpdateDL) {
        if (isDiffDL) {
            mDisplayListMaker->diff();
        }

        if (mBtkPlayer != nullptr) {
            mBtkPlayer->endDiff();
        }

        if (mBrkPlayer != nullptr) {
            mBrkPlayer->endDiff();
        }

        if (mBtpPlayer != nullptr) {
            mBtpPlayer->endDiff();
        }

        if (mBpkPlayer != nullptr) {
            mBpkPlayer->endDiff();
        }
    }

    OSUnlockMutex(&MR::MutexHolder< 0 >::sMutex);
}

void ModelManager::startBck(const char* pBckName, const char* pActorAnimName) {
    mXanimePlayer->changeAnimationBck(pBckName);
    mXanimePlayer->changeInterpoleFrame(0);
    changeBckSetting(pBckName, pActorAnimName, nullptr);
}

void ModelManager::startBckWithInterpole(const char* pBckName, s32 interpole) {
    mXanimePlayer->changeAnimationBck(pBckName);
    mXanimePlayer->changeInterpoleFrame(0);
    mXanimePlayer->changeInterpoleFrame(interpole);
}

void ModelManager::startBtk(const char* pBtkName) {
    stopBtk();
    mBtkPlayer->start(pBtkName);
    mDisplayListMaker->onCurFlagBtk(mBtkPlayer->mAnmRes);
}

void ModelManager::startBrk(const char* pBrkName) {
    stopBrk();
    mBrkPlayer->start(pBrkName);
    mDisplayListMaker->onCurFlagBrk(mBrkPlayer->mAnmRes);
}

void ModelManager::startBtp(const char* pBtpName) {
    stopBtp();
    mBtpPlayer->start(pBtpName);
    mDisplayListMaker->onCurFlagBtp(mBtpPlayer->mAnmRes);
}

void ModelManager::startBpk(const char* pBpkName) {
    stopBpk();
    mBpkPlayer->start(pBpkName);
    mDisplayListMaker->onCurFlagBpk(mBpkPlayer->mAnmRes);
}

void ModelManager::startBva(const char* pBvaName) {
    stopBva();
    mBvaPlayer->start(pBvaName);
}

void ModelManager::stopBtk() {
    if (mBtkPlayer->mAnmRes != nullptr) {
#ifdef TARGET_PC
        settleLists(this);
#endif
        mDisplayListMaker->offCurFlagBtk(mBtkPlayer->mAnmRes);
        mBtkPlayer->stop();
    }
}

void ModelManager::stopBrk() {
    if (mBrkPlayer->mAnmRes != nullptr) {
#ifdef TARGET_PC
        settleLists(this);
#endif
        mDisplayListMaker->offCurFlagBrk(mBrkPlayer->mAnmRes);
        mBrkPlayer->stop();
    }
}

void ModelManager::stopBtp() {
    if (mBtpPlayer->mAnmRes != nullptr) {
#ifdef TARGET_PC
        settleLists(this);
#endif
        mDisplayListMaker->offCurFlagBtp(mBtpPlayer->mAnmRes);
        mBtpPlayer->stop();
    }
}

void ModelManager::stopBpk() {
    if (mBpkPlayer->mAnmRes != nullptr) {
#ifdef TARGET_PC
        settleLists(this);
#endif
        mDisplayListMaker->offCurFlagBpk(mBpkPlayer->mAnmRes);
        mBpkPlayer->stop();
    }
}

void ModelManager::stopBva() {
    if (mBvaPlayer->mAnmRes != nullptr) {
        mBvaPlayer->stop();
    }
}

J3DFrameCtrl* ModelManager::getBckCtrl() const {
    return mXanimePlayer->_20;
}

J3DFrameCtrl* ModelManager::getBtkCtrl() const {
    return &mBtkPlayer->mFrameCtrl;
}

J3DFrameCtrl* ModelManager::getBrkCtrl() const {
    return &mBrkPlayer->mFrameCtrl;
}

J3DFrameCtrl* ModelManager::getBtpCtrl() const {
    return &mBtpPlayer->mFrameCtrl;
}

J3DFrameCtrl* ModelManager::getBpkCtrl() const {
    return &mBpkPlayer->mFrameCtrl;
}

J3DFrameCtrl* ModelManager::getBvaCtrl() const {
    return &mBvaPlayer->mFrameCtrl;
}

bool ModelManager::isBckStopped() const {
    return mXanimePlayer->_24[mXanimePlayer->_54].checkState(1);
}

bool ModelManager::isBtkStopped() const {
    if (mBtkPlayer != nullptr) {
        return mBtkPlayer->isStop();
    }

    return false;
}

bool ModelManager::isBrkStopped() const {
    if (mBrkPlayer != nullptr) {
        return mBrkPlayer->isStop();
    }

    return false;
}

bool ModelManager::isBtpStopped() const {
    if (mBtpPlayer != nullptr) {
        return mBtpPlayer->isStop();
    }

    return false;
}

bool ModelManager::isBpkStopped() const {
    if (mBpkPlayer != nullptr) {
        return mBpkPlayer->isStop();
    }

    return false;
}

bool ModelManager::isBvaStopped() const {
    if (mBvaPlayer != nullptr) {
        return mBvaPlayer->isStop();
    }

    return false;
}

bool ModelManager::isBtkPlaying(const char* pBtkName) const {
    return mBtkPlayer->isPlaying(pBtkName);
}

bool ModelManager::isBrkPlaying(const char* pBrkName) const {
    return mBrkPlayer->isPlaying(pBrkName);
}

bool ModelManager::isBpkPlaying(const char* pBpkName) const {
    return mBpkPlayer->isPlaying(pBpkName);
}

bool ModelManager::isBtpPlaying(const char* pBtpName) const {
    return mBtpPlayer->isPlaying(pBtpName);
}

bool ModelManager::isBvaPlaying(const char* pBvaName) const {
    return mBvaPlayer->isPlaying(pBvaName);
}

void ModelManager::initJointTransform() {
    mXanimePlayer->mCore->enableJointTransform(getJ3DModelData());
}

XjointTransform* ModelManager::getJointTransform(const char* pJointName) {
    s32 index = getJ3DModel()->getModelData()->getJointName()->getIndex(pJointName);
    return mXanimePlayer->mCore->getJointTransform(index);
}

ResourceHolder* ModelManager::getResourceHolder() const {
    if (mXanimeResourceTable == nullptr) {
        return mModelResourceHolder;
    }

    return mXanimeResourceTable->mResourceHolder;
}

ResourceHolder* ModelManager::getModelResourceHolder() const {
    return mModelResourceHolder;
}

J3DModel* ModelManager::getJ3DModel() const {
    if (mXanimePlayer == nullptr) {
        return mModel;
    }

    return mXanimePlayer->mModel;
}

J3DModelData* ModelManager::getJ3DModelData() const {
    return getJ3DModel()->mModelData;
}

const char* ModelManager::getPlayingBckName() const {
    if (mXanimePlayer != nullptr) {
        return mXanimePlayer->getCurrentBckName();
    }

    return nullptr;
}

void ModelManager::initModelAndAnimation(ResourceHolder* pModelHolder, const char* pModelName, ResourceHolder* pAnimationHolder, J3DMdlFlag flags) {
    mModelResourceHolder = pModelHolder;
    if (pAnimationHolder->mMotionResTable->mCount == 0) {
        mModel = MR::newJ3DModel(pModelHolder, pModelName, flags);
    } else {
        mXanimeResourceTable = MR::newXanimeResourceTable(pAnimationHolder);
        mXanimePlayer = MR::newXanimePlayer(pModelHolder, pModelName, pAnimationHolder, flags, mXanimeResourceTable);
    }
}

void ModelManager::initMaterialAnm() {
    ResourceHolder* pResourceHolder = getResourceHolder();
    J3DModelData* pModelData = getJ3DModelData();

    if (pResourceHolder->mMaterialBuf == nullptr) {
        pResourceHolder->newMaterialAnmBuffer(pModelData);
    }

    if (pResourceHolder->mBtkResTable->mCount != 0) {
        mBtkPlayer = new BtkPlayer(pResourceHolder, pModelData);
    }

    if (pResourceHolder->mBrkResTable->mCount != 0) {
        mBrkPlayer = new BrkPlayer(pResourceHolder, pModelData);
    }

    if (pResourceHolder->mBtpResTable->mCount != 0) {
        mBtpPlayer = new BtpPlayer(pResourceHolder, pModelData);
    }

    if (pResourceHolder->mBpkResTable->mCount != 0) {
        mBpkPlayer = new BpkPlayer(pResourceHolder, pModelData);
    }
}

void ModelManager::initVisibilityAnm() {
    ResourceHolder* pResourceHolder = getResourceHolder();

    if (pResourceHolder->mBvaResTable->mCount != 0) {
        mBvaPlayer = new BvaPlayer(pResourceHolder->getBvaResTable(), getJ3DModel());
    }
}

void ModelManager::calc() {
    if (mXanimePlayer != nullptr) {
        mXanimePlayer->calcAnm(0);
    }

    if (mBvaPlayer != nullptr) {
        mBvaPlayer->calc();
    }

    OSLockMutex(&MR::MutexHolder< 0 >::sMutex);
    getJ3DModel()->calc();
    OSUnlockMutex(&MR::MutexHolder< 0 >::sMutex);

    if (mXanimePlayer != nullptr) {
        mXanimePlayer->clearAnm(0);
    }
}

void ModelManager::changeBckSetting(const char* pBckName, const char* pActorAnimName, XanimePlayer* pXanimePlayer) {
    if (pXanimePlayer == nullptr) {
        pXanimePlayer = mXanimePlayer;
    }

    BckCtrl* pBckCtrl = getResourceHolder()->mBckCtrl;

    if (pBckCtrl != nullptr) {
        if (pActorAnimName == nullptr) {
            pActorAnimName = pBckName;
        }

        pBckCtrl->changeBckSetting(pActorAnimName, pXanimePlayer);
    }
}

void ModelManager::init(const char* pModelName, const char* pAnimationName, bool deferDisplayList) {
    char modelArchive[64];
    snprintf(modelArchive, sizeof(modelArchive), "%s.arc", pModelName);
    ResourceHolder* modelHolder = MR::createAndAddResourceHolder(modelArchive);
    ResourceHolder* animationHolder;
    if (pAnimationName == nullptr) {
        animationHolder = modelHolder;
    } else {
        char animationArchive[64];
        snprintf(animationArchive, sizeof(animationArchive), "%s.arc", pAnimationName);
        animationHolder = MR::createAndAddResourceHolder(animationArchive);
    }

    bool hasMaterialAnm = animationHolder->isExistMaterialAnm();
    bool hasDiffMaterial = DisplayListMaker::isExistDiffMaterial(static_cast< J3DModelData* >(modelHolder->mModelResTable->getRes(pModelName)));
    J3DMdlFlag flags = J3DMdlFlag_UseSharedDL;
    if (deferDisplayList || hasMaterialAnm || hasDiffMaterial) {
        flags = static_cast< J3DMdlFlag >(flags | J3DMdlFlag_DifferedDLBuffer);
    }

    initModelAndAnimation(modelHolder, pModelName, animationHolder, flags);
    initVisibilityAnm();
    if (hasMaterialAnm) {
        initMaterialAnm();
    }

    if (flags & J3DMdlFlag_DifferedDLBuffer) {
        mDisplayListMaker = new DisplayListMaker(getJ3DModel(), getResourceHolder());
        if (!deferDisplayList) {
            mDisplayListMaker->newDifferedDisplayList();
        }
    }
}

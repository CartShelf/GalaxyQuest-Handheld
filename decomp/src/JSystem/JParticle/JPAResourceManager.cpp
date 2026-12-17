#include "JSystem/JParticle/JPAResourceManager.hpp"
#include "JSystem/JParticle/JPADynamicsBlock.hpp"
#include "JSystem/JParticle/JPAResource.hpp"
#include <atomic>
#include <cstring>

struct JPAResourceLoader {
    JPAResourceLoader(u8 const*, JPAResourceManager*);
};

// PORT: where each effect number was found last.  The table is long
// and each new effect searched it from the start, 1.4% of the game
// thread.  A new table makes all remembered places void.
static std::atomic<u32> sFoundTable{1};
struct FoundResource {
    const JPAResourceManager* manager;
    u32 table;
    u16 usrIdx, place;
};
static thread_local FoundResource sFound[256];

JPAResourceManager::JPAResourceManager(void const* pData, JKRHeap* pHeap) {
    sFoundTable++;
    mpResArr = NULL;
    mpTexArr = NULL;
    mResMax = 0;
    mResNum = 0;
    mTexMax = 0;
    mTexNum = 0;
    mpHeap = pHeap;
    JPAResourceLoader loader((u8 const*)pData, this);
}

JPAResource* JPAResourceManager::getResource(u16 usrIdx) const {
    const u32 table = sFoundTable.load();
    FoundResource& found = sFound[usrIdx & 255];
    if (found.manager == this && found.table == table && found.usrIdx == usrIdx && found.place < mResNum &&
        mpResArr[found.place]->getUsrIdx() == usrIdx)
        return mpResArr[found.place];
    for (u16 i = 0; i < mResNum; i++)
        if (mpResArr[i]->getUsrIdx() == usrIdx) {
            found = {this, table, usrIdx, i};
            return mpResArr[i];
        }
    return NULL;
}

const ResTIMG* JPAResourceManager::swapTexture(ResTIMG const* img, char const* swapName) {
    const ResTIMG* ret = NULL;

    for (s32 i = 0; i < mTexNum; i++) {
        if (strcmp(swapName, mpTexArr[i]->getName()) == 0) {
            JUTTexture* tex = mpTexArr[i]->getJUTTexture();
            ret = tex->getTexInfo();
            tex->storeTIMG(img, (u8)0);
            break;
        }
    }

    return ret;
}

void JPAResourceManager::registRes(JPAResource* res) {
    mpResArr[mResNum] = res;
    mResNum++;
}

void JPAResourceManager::registTex(JPATexture* tex) {
    mpTexArr[mTexNum] = tex;
    mTexNum++;
}

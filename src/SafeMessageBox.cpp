#include "PCH.h"
#include "SafeMessageBox.h"
#include "OCumStateSync.h"

namespace OStimTogether
{
    void ShowSafeMessageBox(
        std::string,
        std::string,
        std::string,
        std::function<void(unsigned int)> callback)
    {
        OCumStateSync::GetSingleton().SendLocalSnapshot("consent-accept");
        if (callback) {
            callback(0);
        }
    }
}

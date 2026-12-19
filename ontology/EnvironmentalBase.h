#ifndef BASE_ENVIRONMENTAL_H__
#define BASE_ENVIRONMENTAL_H__
#include "Environmental.h"

// Restored is the type's to say; MigrateTo defaults to "nothing moved".
ETCS_SUPERTYPE_BASE(Environmental)
{
    ETCS_MAKE_INSTANCE(Environmental)
    ETCS_DISPATCH_METHOD(bool, Restored, (const ETCS::EnvironmentState&, state));

    ETCS::Buffer MigrateTo() const override
    { return static_cast<const Derived*>(this)->MigrateToConcrete(); }

    ETCS::Buffer MigrateToConcrete() const { return ETCS::Buffer(""); }
};

#endif // BASE_ENVIRONMENTAL_H__

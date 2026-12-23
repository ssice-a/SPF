#pragma once
#include "Commandlets/Commandlet.h"
#include "SpfCreateCommandlet.generated.h"

UCLASS()
class USpfCreateCommandlet final : public UCommandlet {
    GENERATED_BODY()
public:
    virtual int32 Main(const FString& Params) override;
};

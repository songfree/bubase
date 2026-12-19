#pragma once
#include "public.h"
#include "BpcHead.h"

class CIMsgProc
{
public:
    CIMsgProc()
    {

    }
    virtual ~CIMsgProc()
    {

    }

    virtual bool PushMsgData(int clientindex,S_BPC_RSMSG data)=0;

};


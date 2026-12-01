#include "connection.h"

// No Discord client on this platform: never connects.

int GetProcessId()
{
    return 0;
}

static BaseConnection Connection;

/*static*/ BaseConnection* BaseConnection::Create()
{
    return &Connection;
}

/*static*/ void BaseConnection::Destroy(BaseConnection*& c)
{
    c = nullptr;
}

bool BaseConnection::Open()
{
    return false;
}

bool BaseConnection::Close()
{
    return true;
}

bool BaseConnection::Write(const void* data, size_t length)
{
    return false;
}

bool BaseConnection::Read(void* data, size_t length)
{
    return false;
}

#pragma once
#include "socket_namespace.h"

namespace Capcomp {
long prepare_property_mapping(File_object &file);
void initialize_properties(File_namespace &files);
std::shared_ptr<Unix_service> property_service();
}

#ifndef NMC_KUBERNETES_MERGE_PATCH_H
#define NMC_KUBERNETES_MERGE_PATCH_H

#include <memory>
#include <stdexcept>

#include <kubernetes/include/generic.h>
#include <kubernetes/include/list.h>

namespace NMC::Server {

    inline char* mergePatchNamespacedResource(genericClient_t* client, const char* ns,
                                              const char* name, const char* body) {
        // The generated client otherwise sends application/json, which Kubernetes
        // rejects for PATCH even though the same body is valid JSON merge patch.
        std::unique_ptr<list_t, decltype(&list_freeList)> contentTypes(list_createList(), &list_freeList);
        if (!contentTypes) throw std::runtime_error("Patch content type could not be allocated.");
        char contentType[] = "application/merge-patch+json";
        list_addElement(contentTypes.get(), contentType);
        return Generic_patchNamespacedResource(client, ns, name, body,
            nullptr, nullptr, nullptr, nullptr, contentTypes.get());
    }

} // namespace NMC::Server

#endif // NMC_KUBERNETES_MERGE_PATCH_H

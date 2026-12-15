declare module "cfabric:native" {
    export interface NativeModule {}

    export type Int32 = number;
    /** Borrowed opaque pointer. It can only be passed to another typed function. */
    export type NativeHandle = { readonly __cfabricHandle: never };

    export const NativeModuleRegistry: {
        getEnforcing<T extends NativeModule>(symbolPrefix: string): T;
    };
}

import type { Int32, NativeModule } from "cfabric:native";
import { NativeModuleRegistry } from "cfabric:native";
export interface Spec extends NativeModule { quote(units: Int32): Int32; }
export default NativeModuleRegistry.getEnforcing<Spec>("py_");

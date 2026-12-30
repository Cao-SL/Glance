package up;

import lombok.experimental.FieldNameConstants;

@FieldNameConstants
class Row {
    private String userName;
    String key() { return Names.USER_NAME + Row.Names.USER_NAME; }
}

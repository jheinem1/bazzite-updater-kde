import QtQuick
import QtQuick.Controls // Required for grabScrollbar to find a scrollbar
import org.kde.kirigamiaddons.formcard as FormCard
import io.github.rfrench3.controllable as GP

FormCard.AboutPage {
    id: page
    title: i18nc("@title", "About Application")

    GP.PageNavigation {
        targetScrollbar: page.grabScrollbar(page)
        active: !globalDrawer.controllerNavigationActive
    }


    // Older Kirigami Addons draw a separator after Homepage even when all
    // other links are hidden. Newer AboutPages use a grid and have none.
    Component.onCompleted: Qt.callLater(function () {
        page.hideOrphanedHomepageSeparator(page.flickable.contentItem)
    })

    function hideOrphanedHomepageSeparator(item) {
        for (const child of item.children) {
            if (child instanceof FormCard.FormDelegateSeparator
                    && child.above instanceof FormCard.FormLinkDelegate
                    && child.above.url.toString() === page.aboutData.homepage
                    && child.below instanceof FormCard.FormLinkDelegate) {
                const links = item.children.filter(sibling =>
                    sibling instanceof FormCard.FormLinkDelegate && sibling !== child.above)
                child.visible = Qt.binding(() => child.above.visible
                    && links.some(link => link.visible))
                return true
            }
            if (hideOrphanedHomepageSeparator(child))
                return true
        }
        return false
    }

    function grabScrollbar(item) {
        if (item.contentItem?.ScrollBar?.vertical)
            return item.contentItem.ScrollBar.vertical;

        if (item.parent)
            return grabScrollbar(item.parent);

        console.warn("Parent scrollbar not found, controller scrolling will not function!");
    }
}
